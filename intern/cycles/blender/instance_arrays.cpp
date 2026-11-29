/* SPDX-FileCopyrightText: 2026 USD Nodes
 *
 * SPDX-License-Identifier: Apache-2.0 */

/* Blender's Geometry Nodes instances as Cycles instance arrays (USD Nodes plan 32 › B1, our Cycles' instance arrays,
 * ADR 0082). Blender's dupli list gives one Cycles object per copy; an object whose evaluated geometry places mesh
 * objects instead gets one InstanceArray per placed object — one prototype, the copies' transforms and Blender's own
 * per-copy random ids (as object_dupli.cc's make_dupli computes them), so materials render as with the copies. Its
 * copies are then skipped in the object loop. Everything else stays the copies it was: collection and geometry
 * references, objects that place things themselves, particles, vertex / face instancing, motion blur, culling, and
 * materials reading Object or Instancer attributes (per-copy values the arrays do not carry yet). */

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
#include "BKE_instances.hh"
#include "BKE_object_types.hh"
#include "BLI_hash_c.hh"
#include "BLI_listbase.hh"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"

#include <cstdlib>

CCL_NAMESPACE_BEGIN

struct BlenderInstanceArrays {
  vector<InstanceArray *> arrays;
  /* Outside the scene's objects: what each array's placements copy. */
  vector<unique_ptr<Object>> prototypes;
};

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
  const blender::bke::GeometrySet &geometry = *b_ob.runtime->geometry_set_eval;
  return (b_ob.type != blender::OB_MESH && geometry.get_mesh()) ||
         (b_ob.type != blender::OB_VOLUME && geometry.get_volume()) ||
         (!ELEM(b_ob.type, blender::OB_CURVES_LEGACY, blender::OB_FONT, blender::OB_CURVES) &&
          geometry.has<blender::bke::CurveComponent>()) ||
         (b_ob.type != blender::OB_POINTCLOUD && geometry.get_pointcloud()) ||
         (b_ob.type != blender::OB_GREASE_PENCIL && geometry.get_grease_pencil());
}

/* Blender's random id of the copy of `b_ob` placed by root object `root` whose persistent ids are `inner` (when the
 * reference wraps the object, see Placed) and `id` (object_dupli.cc, make_dupli: innermost first). */
static uint dupli_random_id(const blender::Object &b_ob, const blender::Object &root, const int inner, const int id,
                            const bool wrapped)
{
  uint random_id = blender::BLI_hash_string(b_ob.id.name + 2);
  if (wrapped) {
    random_id = blender::BLI_hash_int_2d(random_id, uint(inner));
  }
  random_id = blender::BLI_hash_int_2d(random_id, uint(id));
  if (&root != &b_ob) {
    random_id ^= blender::BLI_hash_int(blender::BLI_hash_string(root.id.name + 2));
  }
  return random_id;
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
  /* Motion blur needs the elements' steps (plan 32 › C). */
  return (b_scene->r.mode & blender::R_MBLUR) == 0;
}

bool BlenderSync::sync_instance_arrays(blender::ViewLayer &b_view_layer,
                                       blender::Object &b_ob,
                                       BlenderObjectCulling &culling)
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
    return copies("off: motion blur or CYCLES_INSTANCE_ARRAYS=0");
  }
  if (culling.enabled()) {
    return copies("culling");
  }
  if (places_by_itself(b_ob)) {
    return copies("it places objects by itself too");
  }
  if (has_other_components(b_ob)) {
    return copies("other components besides its instances");
  }
  const blender::Span<blender::bke::InstanceReference> references = instances->references();
  vector<Placed> resolved;
  for (const blender::bke::InstanceReference &reference : references) {
    const Placed placed = resolve_reference(reference);
    if (!placed.object) {
      return copies("a collection or geometry reference");
    }
    if (placed.object->type != blender::OB_MESH || places_by_itself(*placed.object) || instances_of(*placed.object)) {
      return copies("a placed object that is not a plain mesh object");
    }
    resolved.push_back(placed);
  }

  /* One prototype per placed object, synced as Blender's copies of it are. */
  vector<Object *> prototypes(references.size(), nullptr);
  vector<unique_ptr<Object>> made;
  for (size_t r = 0; r < references.size(); r++) {
    blender::Object &placed = *resolved[r].object;
    bool use_holdout = false;
    const PathRayVisibility visibility = object_visibility(b_view_layer, b_ob, placed, use_holdout);
    if (visibility == PATH_RAY_VISIBILITY_NONE) {
      continue;
    }
    const bool adaptive = object_subdivision_type(placed, preview, use_adaptive_subdivision) !=
                          Mesh::SUBDIVISION_NONE;
    BObjectInfo b_ob_info{&placed, &placed, object_get_data(placed, adaptive), adaptive};
    Geometry *geometry = sync_geometry(b_ob_info, false, false, nullptr);
    if (!geometry || needs_per_copy_attributes(geometry)) {
      return copies("per-copy Object / Instancer attributes"); /* the geometry stays synced: the copies use it */
    }
    unique_ptr<Object> prototype = make_unique<Object>();
    prototype->set_geometry(geometry);
    sync_object_settings(prototype.get(), b_ob, placed, b_ob_info, use_holdout, visibility);
    prototype->set_tfm(transform_identity());
    prototypes[r] = prototype.get();
    made.push_back(std::move(prototype));
  }

  /* The copies: Blender's dupli matrix is the owner's transform × the instance's (the placed object's own transform is
   * not applied), its random id Blender's. */
  const blender::float4x4 owner = b_ob.object_to_world();
  const blender::Span<blender::float4x4> transforms = instances->transforms();
  const blender::Span<int> handles = instances->reference_handles();
  const blender::Span<int> ids = instances->unique_ids();
  InstanceExpansion *expansion = InstanceExpansion::get(scene);
  if (!instance_arrays_) {
    instance_arrays_ = new BlenderInstanceArrays();
  }
  vector<InstanceArray *> arrays(references.size(), nullptr);
  for (size_t r = 0; r < references.size(); r++) {
    if (prototypes[r]) {
      arrays[r] = expansion->create_array();
      arrays[r]->object = prototypes[r];
      arrays[r]->steps.resize(1);
      instance_arrays_->arrays.push_back(arrays[r]);
    }
  }
  for (int64_t i = 0; i < transforms.size(); i++) {
    InstanceArray *array = arrays[handles[i]];
    if (!array) {
      continue;
    }
    const Placed &placed = resolved[handles[i]];
    array->steps[0].push_back(get_transform(owner * transforms[i] * placed.wrapper));
    array->random_ids.push_back(dupli_random_id(*placed.object, b_ob, placed.inner_id, ids[i], placed.wrapped));
  }
  for (unique_ptr<Object> &prototype : made) {
    instance_arrays_->prototypes.push_back(std::move(prototype));
  }
  expansion->tag_update(scene);
  LOG_DEBUG << "Instance arrays: " << b_ob.id.name + 2 << " places " << transforms.size() << " copies of "
            << references.size() << " objects";
  return true;
}

void BlenderSync::free_instance_arrays()
{
  if (!instance_arrays_) {
    return;
  }
  InstanceExpansion *expansion = InstanceExpansion::find(scene);
  if (expansion) {
    for (InstanceArray *array : instance_arrays_->arrays) {
      expansion->delete_array(scene, array);
    }
    expansion->tag_update(scene);
  }
  delete instance_arrays_;
  instance_arrays_ = nullptr;
}

CCL_NAMESPACE_END
