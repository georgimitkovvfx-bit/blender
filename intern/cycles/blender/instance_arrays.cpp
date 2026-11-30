/* SPDX-FileCopyrightText: 2026 USD Nodes
 *
 * SPDX-License-Identifier: Apache-2.0 */

/* Blender's Geometry Nodes instances as Cycles instance arrays (USD Nodes plan 32 › B, our Cycles' instance arrays,
 * ADR 0082). Blender's dupli list gives one Cycles object per copy, nesting flattened; an object whose evaluated
 * geometry places mesh objects — which may place mesh objects in turn (trees of leaves) — gets a chain of arrays per
 * placed mesh instead: one array per level, a group holding the next, the innermost placing one prototype; the root
 * carries Blender's own random id of every placement (object_dupli.cc's make_dupli), so materials render as with the
 * copies, and the kernel traces the nesting. Its copies are then skipped in the object loop. Everything else stays the
 * copies it was: collection and geometry references, objects that place things themselves, particles, vertex / face
 * instancing, motion blur, culling, and materials reading Object or Instancer attributes. */

#include "blender/object_cull.h"
#include "blender/sync.h"
#include "blender/util.h"

#include "scene/geometry.h"
#include "scene/mesh.h"
#include "scene/instance.h"
#include "scene/object.h"
#include "scene/scene.h"

#include "util/log.h"

#include "BKE_geometry_set.hh"
#include "BKE_geometry_set_instances.hh"
#include "BKE_instances.hh"
#include "BKE_object_types.hh"
#include "DEG_depsgraph_query.hh"
#include "BLI_hash_c.hh"
#include "BLI_listbase.hh"
#include "DNA_mesh_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"

#include <cstdlib>
#include <functional>
#include <unordered_map>

CCL_NAMESPACE_BEGIN

/* One chain as made: its arrays (outer first), each level's element by Blender's instance id (to find a copy again at a
 * motion step), and its prototype (null: nothing rendered). */
struct ChainRecord {
  vector<InstanceArray *> arrays;
  vector<std::unordered_map<int, size_t>> elements;
  Object *prototype = nullptr;
};

/* What one owner placed: kept from sync to sync until it or an object its chains place changes. */
struct OwnerArrays {
  /* Its chains in the order collect_chains gives them (the motion passes find them again in that order). */
  vector<ChainRecord> chains;
  /* The chains' root arrays (deleting one deletes its placements), every array and the groups between them. */
  vector<InstanceArray *> roots;
  vector<InstanceArray *> all;
  vector<InstanceGroup *> groups;
  /* Outside the scene's objects: what each array's placements copy. */
  vector<unique_ptr<Object>> prototypes;
  /* The owner and every object its chains place, by session id (a local and a linked object may share a name): an
   * update of one of them rebuilds the owner. */
  set<uint32_t> objects;
  /* The view layer it was made for (its holdout and indirect-only settings are the prototypes'). */
  std::string view_layer;
  bool seen = false;
};

struct BlenderInstanceArrays {
  /* By the owner's session id. */
  std::unordered_map<uint32_t, OwnerArrays> owners;
};

static void free_owner(Scene *scene, OwnerArrays &owner)
{
  InstanceExpansion *expansion = InstanceExpansion::find(scene);
  if (!expansion) {
    return;
  }
  for (InstanceArray *array : owner.roots) {
    expansion->delete_array(scene, array); /* a root: its placements too */
  }
  for (InstanceGroup *group : owner.groups) {
    expansion->delete_group(scene, group);
  }
  for (InstanceArray *array : owner.all) {
    if (std::find(owner.roots.begin(), owner.roots.end(), array) == owner.roots.end()) {
      expansion->delete_array(scene, array);
    }
  }
  expansion->tag_update(scene);
}

static bool places_by_itself(const blender::Object &b_ob)
{
  constexpr int dupli_flags = blender::OB_DUPLIVERTS | blender::OB_DUPLIFACES | blender::OB_DUPLICOLLECTION |
                              blender::OB_DUPLIPARTS;
  return (b_ob.transflag & dupli_flags) != 0 || !BLI_listbase_is_empty(&b_ob.particlesystem);
}

static const blender::bke::Instances *instances_of(const blender::Object &b_ob)
{
  const blender::bke::GeometrySet *geometry = b_ob.runtime->geometry_set_eval;
  return geometry ? geometry->get_instances() : nullptr;
}

/* Components of the owner's geometry Blender makes copies of besides its instances (make_duplis_geometry_set_impl):
 * with any, its instances' persistent ids get one more level — left to the copies. */
static bool has_other_components(const blender::Object &b_ob)
{
  if (!b_ob.runtime->geometry_set_eval) {
    return false;
  }
  const blender::bke::GeometrySet &geometry = *b_ob.runtime->geometry_set_eval;
  return (b_ob.type != blender::OB_MESH && geometry.get_mesh()) ||
         (b_ob.type != blender::OB_VOLUME && geometry.get_volume()) ||
         (!ELEM(b_ob.type, blender::OB_CURVES_LEGACY, blender::OB_FONT, blender::OB_CURVES) &&
          geometry.has<blender::bke::CurveComponent>()) ||
         (b_ob.type != blender::OB_POINTCLOUD && geometry.get_pointcloud()) ||
         (b_ob.type != blender::OB_GREASE_PENCIL && geometry.get_grease_pencil());
}

/* Viewport or final render: the restrict and Show Instancer flags Blender's dupli list reads. */
struct ChainMode {
  int hide;
  int show_instancer;
  explicit ChainMode(const bool render)
      : hide(render ? blender::OB_HIDE_RENDER : blender::OB_HIDE_VIEWPORT),
        show_instancer(render ? blender::OB_DUPLI_FLAG_RENDER : blender::OB_DUPLI_FLAG_VIEWPORT)
  {
  }
};

/* Blender makes no duplis of an object disabled in this mode (object_dupli.cc, get_dupli_generator): a placed object's
 * own instances are then not placed, its copies still render. */
static bool makes_nested_copies(const blender::Object &b_ob, const ChainMode &mode)
{
  return (b_ob.visibility_flag & mode.hide) == 0;
}

/* A copy of `b_ob` shows its own mesh unless it has instances and Show Instancer is off (BKE_object_visibility on the
 * dupli iterator's copy, whatever its restrict flags). */
static bool copy_shows_itself(const blender::Object &b_ob, const ChainMode &mode)
{
  return !blender::bke::object_has_geometry_set_instances(b_ob) ||
         (b_ob.duplicator_visibility_flag & mode.show_instancer) != 0;
}

/* What a reference places: an object, directly or — as Object Info › As Instance gives it — wrapped in a geometry
 * holding nothing but one instance of it (make_duplis_geometry_set_impl recurses into the wrapper: one more transform
 * and one more persistent id). Null: something else. */
struct Placed {
  blender::Object *object = nullptr;
  blender::float4x4 wrapper = blender::float4x4::identity();
  int inner_id = 0;
  bool wrapped = false;
};

static Placed resolve_reference(const blender::bke::InstanceReference &reference)
{
  using Type = blender::bke::InstanceReference::Type;
  Placed placed;
  if (reference.type() == Type::Object) {
    placed.object = &reference.object();
    return placed;
  }
  if (reference.type() != Type::GeometrySet) {
    return placed;
  }
  const blender::bke::GeometrySet &geometry = reference.geometry_set();
  const blender::bke::Instances *inner = geometry.get_instances();
  if (!inner || inner->instances_num() != 1 || geometry.get_mesh() || geometry.get_volume() ||
      geometry.has<blender::bke::CurveComponent>() || geometry.get_pointcloud() || geometry.get_grease_pencil())
  {
    return placed;
  }
  const blender::bke::InstanceReference &wrapped = inner->references()[inner->reference_handles()[0]];
  if (wrapped.type() != Type::Object) {
    return placed;
  }
  placed.object = &wrapped.object();
  placed.wrapper = inner->transforms()[0];
  placed.inner_id = inner->unique_ids()[0];
  placed.wrapped = true;
  return placed;
}

/* An object's session id, unique and stable while Blender runs; evaluated copies carry 0: the original's. */
uint32_t BlenderSync::instance_arrays_uid(const blender::Object &b_ob)
{
  return blender::DEG_get_original_id(&b_ob.id)->session_uid;
}

static bool needs_per_copy_attributes(Geometry *geometry)
{
  const AttributeRequestSet requests = geometry->needed_attributes();
  for (const AttributeRequest &request : requests.requests) {
    std::string real_name;
    const int type = blender_attribute_name_split_type(request.name, &real_name);
    if (type == blender::SHD_ATTRIBUTE_OBJECT || type == blender::SHD_ATTRIBUTE_INSTANCER) {
      return true;
    }
  }
  return false;
}

bool BlenderSync::instance_arrays_enabled() const
{
  /* CYCLES_INSTANCE_ARRAYS=0: Blender's copies as before (tests compare the two). */
  const char *env = getenv("CYCLES_INSTANCE_ARRAYS");
  if (env && env[0] == '0') {
    return false;
  }
  return true;
}

/* One level of a chain: the elements of an instances component that place one object — their transforms into the
 * parent's space and Blender's persistent ids (the wrapper's, when the reference wraps the object, and the
 * instance's). */
struct ChainLevel {
  vector<Transform> transforms;
  vector<int> ids;
  int inner_id = 0;
  bool wrapped = false;
};

/* Blender's random id of a copy of `b_ob` placed through `levels` (outer first) at `elements` by root object `root`
 * (object_dupli.cc, make_dupli: the persistent ids innermost first). */
static uint chain_random_id(const blender::Object &b_ob,
                            const blender::Object &root,
                            const vector<ChainLevel> &levels,
                            const vector<size_t> &elements)
{
  uint random_id = blender::BLI_hash_string(b_ob.id.name + 2);
  for (size_t l = levels.size(); l-- > 0;) {
    if (levels[l].wrapped) {
      random_id = blender::BLI_hash_int_2d(random_id, uint(levels[l].inner_id));
    }
    random_id = blender::BLI_hash_int_2d(random_id, uint(levels[l].ids[elements[l]]));
  }
  if (&root != &b_ob) {
    random_id ^= blender::BLI_hash_int(blender::BLI_hash_string(root.id.name + 2));
  }
  return random_id;
}

/* Placements one chain may carry a random id each for (4 bytes a placement); beyond, each level's own ids. */
static constexpr size_t kMaxPlacementRandomIds = 200000000;
static constexpr int kMaxChainDepth = 8;

/* The levels of `instances` (one per reference) and what each places; false when one is not a plain mesh object. */
static bool split_levels(const blender::bke::Instances &instances,
                         const blender::float4x4 &parent,
                         vector<ChainLevel> &levels,
                         vector<Placed> &placed)
{
  const blender::Span<blender::bke::InstanceReference> references = instances.references();
  levels.assign(references.size(), ChainLevel());
  placed.clear();
  for (size_t r = 0; r < references.size(); r++) {
    placed.push_back(resolve_reference(references[r]));
    if (!placed.back().object) {
      return false;
    }
    levels[r].inner_id = placed.back().inner_id;
    levels[r].wrapped = placed.back().wrapped;
  }
  const blender::Span<blender::float4x4> transforms = instances.transforms();
  const blender::Span<int> handles = instances.reference_handles();
  const blender::Span<int> ids = instances.unique_ids();
  for (int64_t i = 0; i < transforms.size(); i++) {
    ChainLevel &level = levels[handles[i]];
    level.transforms.push_back(get_transform(parent * transforms[i] * placed[handles[i]].wrapper));
    level.ids.push_back(ids[i]);
  }
  return true;
}

/* An object a chain may place: a mesh object that places nothing by itself and has no other components (Blender
 * makes copies of those), whose own instances (Geometry Nodes) place such objects too. */
static bool chain_object(const blender::Object &b_ob, const int depth, const ChainMode &mode, const char *&reason)
{
  if (b_ob.type != blender::OB_MESH || places_by_itself(b_ob)) {
    reason = "a placed object that is not a plain mesh object";
    return false;
  }
  if (has_other_components(b_ob)) {
    reason = "a placed object with other components (curves, points, volumes)";
    return false;
  }
  const blender::bke::Instances *instances = instances_of(b_ob);
  if (!instances || instances->instances_num() == 0 || !makes_nested_copies(b_ob, mode)) {
    return true;
  }
  if (depth >= kMaxChainDepth) {
    reason = "nesting too deep";
    return false;
  }
  for (const blender::bke::InstanceReference &reference : instances->references()) {
    const Placed placed = resolve_reference(reference);
    if (!placed.object) {
      reason = "a collection or geometry reference";
      return false;
    }
    if (!chain_object(*placed.object, depth + 1, mode, reason)) {
      return false;
    }
  }
  return true;
}

/* Each mesh `b_ob`'s instances place, through the levels above it (outer first): its own mesh at the end of one chain,
 * its own instances one level deeper. False when a reference is not a plain mesh object. */
struct Chain {
  vector<ChainLevel> levels;
  blender::Object *object;
};

static bool collect_chains(const blender::Object &b_ob, const ChainMode &mode, vector<Chain> &chains)
{
  chains.clear();
  const std::function<bool(blender::Object &, vector<ChainLevel> &)> walk = [&](blender::Object &placed,
                                                                               vector<ChainLevel> &levels) {
    chains.push_back({levels, &placed});
    const blender::bke::Instances *inner = instances_of(placed);
    if (!inner || inner->instances_num() == 0 || !makes_nested_copies(placed, mode)) {
      return true;
    }
    vector<ChainLevel> split;
    vector<Placed> objects;
    if (!split_levels(*inner, blender::float4x4::identity(), split, objects)) {
      return false;
    }
    for (size_t r = 0; r < split.size(); r++) {
      levels.push_back(std::move(split[r]));
      const bool ok = walk(*objects[r].object, levels);
      levels.pop_back();
      if (!ok) {
        return false;
      }
    }
    return true;
  };
  const blender::bke::Instances *instances = instances_of(b_ob);
  vector<ChainLevel> top;
  vector<Placed> objects;
  if (!instances || !split_levels(*instances, b_ob.object_to_world(), top, objects)) {
    return false;
  }
  for (size_t r = 0; r < top.size(); r++) {
    vector<ChainLevel> levels{std::move(top[r])};
    if (!walk(*objects[r].object, levels)) {
      return false;
    }
  }
  return true;
}

bool BlenderSync::sync_instance_arrays(blender::ViewLayer &b_view_layer,
                                       blender::Object &b_ob,
                                       BlenderObjectCulling &culling,
                                       const bool render)
{
  const blender::bke::Instances *instances = instances_of(b_ob);
  if (!instances || instances->instances_num() == 0) {
    return false;
  }
  const auto copies = [&](const char *reason) {
    LOG_DEBUG << "Instance arrays: " << b_ob.id.name + 2 << " keeps its copies (" << reason << ")";
    return false;
  };
  if (!instance_arrays_enabled()) {
    return copies("off: CYCLES_INSTANCE_ARRAYS=0");
  }
  if (culling.enabled()) {
    return copies("culling");
  }
  const ChainMode mode(render);
  const char *name = b_ob.id.name + 2;
  const uint32_t uid = instance_arrays_uid(b_ob);
  if (!instance_arrays_) {
    instance_arrays_ = new BlenderInstanceArrays();
  }
  if (const auto kept = instance_arrays_->owners.find(uid); kept != instance_arrays_->owners.end()) {
    /* Rebuilt when an object it places changed, for another view layer, or when a material now reads per-copy
     * attributes (a material update tags no object). */
    const bool changed =
        std::any_of(kept->second.objects.begin(),
                    kept->second.objects.end(),
                    [&](const uint32_t object) { return instance_arrays_updated_.count(object); }) ||
        kept->second.view_layer != b_view_layer.name ||
        std::any_of(kept->second.prototypes.begin(),
                    kept->second.prototypes.end(),
                    [](const unique_ptr<Object> &prototype) {
                      return needs_per_copy_attributes(prototype->get_geometry());
                    });
    if (!changed) {
      /* As made: its prototypes' geometry is still in use (Blender's sync deletes what no object used). */
      for (const unique_ptr<Object> &prototype : kept->second.prototypes) {
        geometry_map.used(prototype->get_geometry());
      }
      kept->second.seen = true;
      LOG_DEBUG << "Instance arrays: " << name << " kept (nothing it places changed)";
      return true;
    }
    free_owner(scene, kept->second);
    instance_arrays_->owners.erase(kept);
  }
  if (places_by_itself(b_ob)) {
    return copies("it places objects by itself too");
  }
  if (has_other_components(b_ob)) {
    return copies("other components besides its instances");
  }
  for (const blender::bke::InstanceReference &reference : instances->references()) {
    const Placed placed = resolve_reference(reference);
    const char *reason = "a collection or geometry reference";
    if (!placed.object || !chain_object(*placed.object, 1, mode, reason)) {
      return copies(reason);
    }
  }

  /* The chains: each object placed through the levels above it, its own mesh at the end of one (a prototype synced as
   * Blender's copies of it are), its own instances one level deeper. */
  vector<Chain> chains;
  if (!collect_chains(b_ob, mode, chains)) {
    return copies("a collection or geometry reference");
  }

  /* Prototypes first: a material reading per-copy Object / Instancer attributes leaves the owner's copies as they are. */
  vector<unique_ptr<Object>> prototypes(chains.size());
  for (size_t c = 0; c < chains.size(); c++) {
    blender::Object &placed = *chains[c].object;
    if (placed.type != blender::OB_MESH) {
      continue;
    }
    const bool adaptive = object_subdivision_type(placed, preview, use_adaptive_subdivision) !=
                          Mesh::SUBDIVISION_NONE;
    BObjectInfo b_ob_info{&placed, &placed, object_get_data(placed, adaptive), adaptive};
    const blender::Mesh *mesh = reinterpret_cast<const blender::Mesh *>(b_ob_info.object_data);
    if (!mesh || mesh->faces_num == 0) {
      continue; /* an object that only places others (a tree of leaves without a trunk) */
    }
    if (!copy_shows_itself(placed, mode)) {
      continue; /* Show Instancer off: Blender's copies of it show only what it places */
    }
    bool use_holdout = false;
    const PathRayVisibility visibility = object_visibility(b_view_layer, b_ob, placed, use_holdout);
    if (visibility == PATH_RAY_VISIBILITY_NONE) {
      continue;
    }
    Geometry *geometry = sync_geometry(b_ob_info, false, false, nullptr);
    if (!geometry) {
      continue;
    }
    if (needs_per_copy_attributes(geometry)) {
      return copies("per-copy Object / Instancer attributes"); /* the geometry stays synced: the copies use it */
    }
    prototypes[c] = make_unique<Object>();
    prototypes[c]->set_geometry(geometry);
    sync_object_settings(prototypes[c].get(), b_ob, placed, b_ob_info, use_holdout, visibility);
    prototypes[c]->set_tfm(transform_identity());
    /* As Blender's copies: the instancer's colour (DEG_iterator_temp_object_from_dupli), and a Geometry Nodes
     * instance's dupli coordinates (orco and uv zero, sync_object's 0.5 * orco - 0.5). */
    prototypes[c]->set_color(make_float3(b_ob.color[0], b_ob.color[1], b_ob.color[2]));
    prototypes[c]->set_alpha(b_ob.color[3]);
    prototypes[c]->set_dupli_generated(make_float3(-0.5f, -0.5f, -0.5f));
    prototypes[c]->set_dupli_uv(zero_float2());

    /* Motion as sync_object_motion_init gives Blender's copies: the steps of the owner and the placed object; the
     * prototype's own motion is the identity (its placements move with their elements). */
    int motion_steps = 0;
    bool use_motion_blur = false;
    const Scene::MotionType need_motion = scene->need_motion();
    if (need_motion == Scene::MOTION_BLUR) {
      motion_steps = object_motion_steps(b_ob, placed, Object::MAX_MOTION_STEPS);
      use_motion_blur = motion_steps && object_use_deform_motion(b_ob, placed);
    }
    else if (need_motion != Scene::MOTION_NONE) {
      motion_steps = 3;
    }
    geometry->set_use_motion_blur(use_motion_blur);
    array<Transform> motion;
    motion.resize(motion_steps, transform_identity());
    prototypes[c]->set_motion(motion);
    for (int step = 0; step < motion_steps; step++) {
      motion_times.insert(prototypes[c]->motion_time(step));
    }
  }

  /* Each chain: an array per level (a group holding the next), the innermost placing the prototype; the root carries
   * Blender's random id of every placement (outer-major), or, for chains too large for that, each level its own. */
  InstanceExpansion *expansion = InstanceExpansion::get(scene);
  size_t placements = 0;
  OwnerArrays &owner = instance_arrays_->owners[uid];
  owner.seen = true;
  owner.view_layer = b_view_layer.name;
  owner.objects.insert(uid);
  for (const Chain &chain : chains) {
    owner.objects.insert(instance_arrays_uid(*chain.object));
  }
  vector<ChainRecord> &records = owner.chains;
  records.assign(chains.size(), ChainRecord());
  for (size_t c = 0; c < chains.size(); c++) {
    if (!prototypes[c]) {
      continue;
    }
    const vector<ChainLevel> &levels = chains[c].levels;
    /* Every step the centre's until a motion pass gives it (a copy missing then keeps still). */
    const size_t num_steps = std::max<size_t>(prototypes[c]->get_motion().size(), 1);
    vector<InstanceArray *> arrays;
    for (const ChainLevel &level : levels) {
      InstanceArray *array = expansion->create_array();
      array->steps.assign(num_steps, level.transforms);
      std::unordered_map<int, size_t> &elements = records[c].elements.emplace_back();
      for (size_t e = 0; e < level.ids.size(); e++) {
        elements.emplace(level.ids[e], e);
      }
      if (!arrays.empty()) {
        InstanceGroup *group = expansion->create_group();
        group->arrays.push_back(array);
        arrays.back()->group = group;
        owner.groups.push_back(group);
      }
      arrays.push_back(array);
    }
    arrays.back()->object = prototypes[c].get();
    records[c].arrays = arrays;
    records[c].prototype = prototypes[c].get();
    owner.roots.push_back(arrays.front());
    for (InstanceArray *array : arrays) {
      owner.all.push_back(array);
    }

    size_t count = 1;
    for (const ChainLevel &level : levels) {
      count *= level.transforms.size();
    }
    placements += count;
    if (count <= kMaxPlacementRandomIds) {
      vector<size_t> elements(levels.size(), 0);
      vector<uint> &random_ids = arrays.front()->placement_random_ids;
      random_ids.resize(count);
      for (size_t flat = 0; flat < count; flat++) {
        size_t rest = flat;
        for (size_t l = levels.size(); l-- > 0;) {
          elements[l] = rest % levels[l].transforms.size();
          rest /= levels[l].transforms.size();
        }
        random_ids[flat] = chain_random_id(*chains[c].object, b_ob, levels, elements);
      }
    }
    else {
      for (size_t l = 0; l < levels.size(); l++) {
        vector<ChainLevel> single(levels.begin() + l, levels.begin() + l + 1);
        for (size_t e = 0; e < levels[l].transforms.size(); e++) {
          arrays[l]->random_ids.push_back(chain_random_id(*chains[c].object, b_ob, single, vector<size_t>{e}));
        }
      }
      LOG_WARNING << "Instance arrays: " << b_ob.id.name + 2 << " places " << count << " copies of "
                  << chains[c].object->id.name + 2 << ": too many for a random id each, each level's own instead";
    }
    owner.prototypes.push_back(std::move(prototypes[c]));
  }
  expansion->tag_update(scene);
  LOG_DEBUG << "Instance arrays: " << b_ob.id.name + 2 << " places " << placements << " copies through "
            << chains.size() << " chains";
  return true;
}

void BlenderSync::sync_instance_arrays_motion(blender::Object &b_ob, const float motion_time, const bool render)
{
  if (!instance_arrays_) {
    return;
  }
  const auto found = instance_arrays_->owners.find(instance_arrays_uid(b_ob));
  if (found == instance_arrays_->owners.end()) {
    return;
  }
  vector<ChainRecord> &records = found->second.chains;
  vector<Chain> chains;
  if (!collect_chains(b_ob, ChainMode(render), chains) || chains.size() != records.size()) {
    LOG_DEBUG << "Instance arrays: " << b_ob.id.name + 2 << " changed its chains at motion time " << motion_time
              << ": its copies keep still there";
    return;
  }
  for (size_t c = 0; c < chains.size(); c++) {
    ChainRecord &record = records[c];
    if (!record.prototype || chains[c].levels.size() != record.arrays.size()) {
      continue;
    }
    const int step = record.prototype->motion_step(motion_time);
    if (step < 0) {
      continue;
    }
    /* The elements Blender still has at this time, found by their instance id. */
    for (size_t l = 0; l < record.arrays.size(); l++) {
      const ChainLevel &level = chains[c].levels[l];
      InstanceArray *array = record.arrays[l];
      for (size_t e = 0; e < level.ids.size(); e++) {
        const auto element = record.elements[l].find(level.ids[e]);
        if (element != record.elements[l].end()) {
          array->steps[step][element->second] = level.transforms[e];
        }
      }
      array->modified = true;
    }
    /* The prototype's deformation, as Blender's copies of it get it. */
    blender::Object &placed = *chains[c].object;
    const bool adaptive = object_subdivision_type(placed, preview, use_adaptive_subdivision) !=
                          Mesh::SUBDIVISION_NONE;
    BObjectInfo b_ob_info{&placed, &placed, object_get_data(placed, adaptive), adaptive};
    sync_geometry_motion(b_ob_info, record.prototype, motion_time, false, nullptr);
  }
  InstanceExpansion::get(scene)->tag_update(scene);
}

void BlenderSync::begin_instance_arrays_sync()
{
  if (instance_arrays_) {
    for (auto &[uid, owner] : instance_arrays_->owners) {
      owner.seen = false;
    }
  }
}

void BlenderSync::end_instance_arrays_sync()
{
  /* Owners not met in this sync (deleted, hidden, no longer placing what arrays carry): their arrays go. */
  if (instance_arrays_) {
    for (auto it = instance_arrays_->owners.begin(); it != instance_arrays_->owners.end();) {
      if (!it->second.seen) {
        free_owner(scene, it->second);
        it = instance_arrays_->owners.erase(it);
      }
      else {
        ++it;
      }
    }
  }
  instance_arrays_updated_.clear();
}

void BlenderSync::free_instance_arrays()
{
  if (!instance_arrays_) {
    return;
  }
  for (auto &[uid, owner] : instance_arrays_->owners) {
    free_owner(scene, owner);
  }
  delete instance_arrays_;
  instance_arrays_ = nullptr;
}

CCL_NAMESPACE_END
