/* SPDX-FileCopyrightText: 2026 USD Nodes
 *
 * SPDX-License-Identifier: Apache-2.0 */

/* USD proxies in Cycles (USD Nodes ADR 0087 › F2, plan 29): the scene's ID property `usdnodes_proxy_layer` names an
 * in-memory USD layer the USD Nodes add-on keeps (every proxy empty a payload with its transform). Blender's Python
 * `pxr` and Blender share one USD library, so the layer is found by its identifier; its stage is synced into this
 * session's scene through the Hydra delegate in embedded mode, after Blender's own objects. Blender's world, camera,
 * integrator and light sets stay Blender's.
 *
 * A final render (F12, an animation, a bake: no 3D view) syncs on the render job's thread while the main thread may
 * edit the viewport's layer, and USD recomposes a stage under its reader when its layer is edited: it reads
 * `usdnodes_proxy_layer_render` instead, a layer the add-on fills on the render's thread only (USD Nodes plan 29 › F2,
 * one layer per thread).
 *
 * Light linking (USD Nodes plan 34 › D3): a proxy is an empty, so Blender's Light Linking reaches it as an object —
 * its evaluated empty has receiver / blocker light sets. Every Cycles object the proxy's prims become (named by their
 * prim path, `/proxies/<placement>/…`) takes the sets of the empty its placement names in its customData
 * (`usdnodes_object`), after each sync. Placements the add-on writes instanceable share prototypes across proxies
 * and keep the default sets: the add-on writes linked proxies not instanceable. Prims inside a proxy are linked by the
 * light's rows in the placement's customData (`usdnodes_links`). */

#include "blender/sync.h"

#ifdef WITH_CYCLES_USD_STAGE

#  include "blender/light_linking.h"
#  include "hydra/stage_scene.h"

#  include "scene/instance.h"
#  include "scene/light.h"
#  include "scene/object.h"
#  include "scene/scene.h"

#  include "util/log.h"
#  include "util/unique_ptr.h"

#  include "BKE_idprop.hh"
#  include "BKE_lib_id.hh"
#  include "DEG_depsgraph_query.hh"
#  include "DNA_object_types.h"
#  include "DNA_scene_types.h"

#  include <algorithm>
#  include <exception>
#  include <array>
#  include <map>
#  include <set>
#  include <unordered_map>
#  include <vector>

#  include <pxr/base/tf/stringUtils.h>
#  include <pxr/base/vt/array.h>
#  include <pxr/usd/sdf/layer.h>
#  include <pxr/usd/usd/prim.h>
#  include <pxr/usd/usd/stage.h>

CCL_NAMESPACE_BEGIN

struct UsdStageSync {
  std::string identifier;
  unique_ptr<HD_CYCLES_NS::HdCyclesStageScene> stage_scene;
  /* Lights have sets of prims inside proxies: they get Blender's own back when the last such link goes. */
  bool has_prim_links = false;
};

static std::string string_property(const blender::Scene &b_scene, const char *name)
{
  const blender::IDProperty *group = b_scene.id.properties;
  const blender::IDProperty *prop = group ? blender::IDP_GetPropertyFromGroup(group, name) : nullptr;
  if (prop == nullptr || prop->type != blender::IDP_STRING) {
    return "";
  }
  return static_cast<const char *>(prop->data.pointer);
}

static std::string proxy_layer_identifier(const blender::Scene &b_scene, const bool final_render)
{
  std::string identifier = string_property(b_scene, "usdnodes_proxy_layer");
  if (final_render && !identifier.empty()) {
    /* An add-on without a render layer: the viewport's, as before. */
    const std::string render = string_property(b_scene, "usdnodes_proxy_layer_render");
    if (!render.empty()) {
      identifier = render;
    }
  }
  return identifier;
}

/* The empty a placement (`/proxies/<name>`) stands for, evaluated; null when the layer does not name one. */
static const blender::Object *placement_empty(blender::Depsgraph &b_depsgraph,
                                              const PXR_NS::UsdStageRefPtr &stage,
                                              const PXR_NS::SdfPath &placement)
{
  const PXR_NS::UsdPrim prim = stage->GetPrimAtPath(placement);
  const PXR_NS::VtValue name = prim ? prim.GetCustomDataByKey(PXR_NS::TfToken("usdnodes_object")) :
                                      PXR_NS::VtValue();
  if (!name.IsHolding<std::string>()) {
    return nullptr;
  }
  blender::Main *bmain = DEG_get_bmain(&b_depsgraph);
  blender::ID *id = blender::BKE_libblock_find_name(
      bmain, blender::ID_OB, name.UncheckedGet<std::string>().c_str());
  return id ? DEG_get_evaluated(&b_depsgraph, reinterpret_cast<blender::Object *>(id)) : nullptr;
}

/* A light's link to a prim inside a proxy: a row of the light's USD Proxy Prims. */
struct PrimLink {
  bool shadow;
  bool include;
  std::string light;
  std::string prim; /* below the proxy, "/wheels/left" */
};

struct PlacementLinks {
  uint sets[2] = {0, 0}; /* the empty's receiver and blocker sets */
  std::vector<PrimLink> rows;
};

/* The rows a placement's customData holds ("usdnodes_links"): "LIGHT\nINCLUDE\n<light>\n<prim>" each. */
static std::vector<PrimLink> prim_links(const PXR_NS::UsdPrim &prim)
{
  std::vector<PrimLink> rows;
  const PXR_NS::VtValue value = prim ? prim.GetCustomDataByKey(PXR_NS::TfToken("usdnodes_links")) :
                                       PXR_NS::VtValue();
  if (!value.IsHolding<PXR_NS::VtArray<std::string>>()) {
    return rows;
  }
  for (const std::string &text : value.UncheckedGet<PXR_NS::VtArray<std::string>>()) {
    std::vector<std::string> parts = PXR_NS::TfStringSplit(text, "\n");
    if (parts.size() == 4) {
      rows.push_back({parts[0] == "SHADOW", parts[1] == "INCLUDE", parts[2], parts[3]});
    }
  }
  return rows;
}

/* `prim` as the proxy's asset has it: UsdImaging re-roots each PointInstancer prototype below a prim of its own,
 * `<prototype>/ForInstancer<hash>/…`, which no row can name (USD Nodes plan 37 > F9: links into a Geometry Nodes
 * scatter of proxies, or below an instancer inside a proxy, reached nothing). */
static std::string asset_path(const std::string &prim)
{
  const std::string marker = "/ForInstancer";
  std::string path;
  size_t start = 0;
  while (start < prim.size()) {
    const size_t end = std::min(prim.find('/', start + 1), prim.size());
    if (prim.compare(start, marker.size(), marker) != 0) {
      path.append(prim, start, end - start);
    }
    start = end;
  }
  return path;
}

/* The state of each light's deepest row over `prim`, of one kind: what differs from the whole proxy. */
static std::map<std::string, bool> prim_states(const std::vector<PrimLink> &rows,
                                               const std::string &prim,
                                               const bool shadow)
{
  std::map<std::string, bool> states;
  std::map<std::string, size_t> depth;
  for (const PrimLink &row : rows) {
    const size_t length = row.prim.size();
    const bool over = prim.compare(0, length, row.prim) == 0 && (prim.size() == length || prim[length] == '/');
    if (row.shadow == shadow && over && (!depth.count(row.light) || length >= depth[row.light])) {
      depth[row.light] = length;
      states[row.light] = row.include;
    }
  }
  return states;
}

/* Blender's own light linking of a light, per kind: which sets it reaches. */
static std::array<uint64_t, 2> light_memberships(blender::Depsgraph &b_depsgraph, const std::string &name)
{
  blender::ID *id = blender::BKE_libblock_find_name(
      DEG_get_bmain(&b_depsgraph), blender::ID_OB, name.c_str());
  const blender::Object *light = id ? DEG_get_evaluated(&b_depsgraph, reinterpret_cast<blender::Object *>(id)) :
                                      nullptr;
  if (light == nullptr) {
    return {LIGHT_LINK_MASK_ALL, LIGHT_LINK_MASK_ALL};
  }
  return {BlenderLightLink::get_light_set_membership(nullptr, *light),
          BlenderLightLink::get_shadow_set_membership(nullptr, *light)};
}

/* Each object of a proxy takes its empty's light and shadow sets (Blender's Light Linking of the empty); a prim with
 * rows of its own takes a set above Blender's, which each light reaches as its rows say (USD Nodes plan 34 > D3). As in
 * USD and Blender, any include makes a light reach only what it includes. Computed anew at each sync; Blender's sync
 * writes every light's own sets at every sync, so what a light gets here is kept in \a r_memberships for it to write
 * instead (plan 37 > D10: the sets flipped, and the light tree was built anew at every viewport sync). Instance arrays'
 * prototypes (outside scene->objects) take
 * their sets too: the placements copy them from there when the arrays are expanded (plan 37 > D6: a PointInstancer
 * inside a linked proxy stayed lit). */
static bool apply_proxy_light_links(blender::Depsgraph &b_depsgraph,
                                    const PXR_NS::UsdStageRefPtr &stage,
                                    Scene *scene,
                                    const bool had_links,
                                    std::unordered_map<std::string, std::array<uint64_t, 4>> &r_memberships)
{
  r_memberships.clear();
  const std::string root = "/proxies/";
  std::unordered_map<std::string, PlacementLinks> placements;
  std::vector<std::pair<Object *, const PlacementLinks *>> proxy_objects;
  std::vector<Object *> other_objects;
  bool has_links = false;
  std::array<std::set<std::string>, 2> including; /* lights that include a prim */
  std::set<std::string> linked_lights;
  std::array<uint, 2> next = {1, 1}; /* the first sets Blender does not use */
  InstanceExpansion *expansion = InstanceExpansion::find(scene);
  std::vector<Object *> objects(scene->objects.begin(), scene->objects.end());
  std::set<const Object *> prototypes;
  if (expansion) {
    for (Object *prototype : expansion->prototype_objects()) {
      if (prototype->name.string().compare(0, root.size(), root) == 0) {
        objects.push_back(prototype);
        prototypes.insert(prototype);
      }
    }
  }
  for (Object *object : objects) {
    const std::string &name = object->name.string();
    if (name.compare(0, root.size(), root) != 0) {
      other_objects.push_back(object);
      next[0] = std::max(next[0], object->get_receiver_light_set() + 1);
      next[1] = std::max(next[1], object->get_blocker_shadow_set() + 1);
      continue;
    }
    const std::string placement = name.substr(0, name.find('/', root.size()));
    auto found = placements.find(placement);
    if (found == placements.end()) {
      PlacementLinks links;
      if (const blender::Object *empty = placement_empty(b_depsgraph, stage, PXR_NS::SdfPath(placement))) {
        links.sets[0] = BlenderLightLink::get_receiver_light_set(nullptr, *empty);
        links.sets[1] = BlenderLightLink::get_blocker_shadow_set(nullptr, *empty);
      }
      links.rows = prim_links(stage->GetPrimAtPath(PXR_NS::SdfPath(placement)));
      for (const PrimLink &row : links.rows) {
        has_links = true;
        linked_lights.insert(row.light);
        if (row.include) {
          including[row.shadow ? 1 : 0].insert(row.light);
        }
      }
      found = placements.emplace(placement, std::move(links)).first;
      next[0] = std::max(next[0], found->second.sets[0] + 1);
      next[1] = std::max(next[1], found->second.sets[1] + 1);
    }
    proxy_objects.emplace_back(object, &found->second);
  }

  /* (the empty's set, the lights with rows over the prim) -> a set of its own, per kind. */
  using SetKey = std::pair<uint, std::map<std::string, bool>>;
  std::array<std::map<SetKey, uint>, 2> own_sets;
  bool changed = false;
  for (const auto &[object, links] : proxy_objects) {
    const std::string &name = object->name.string();
    const size_t below = name.find('/', root.size());
    uint sets[2] = {links->sets[0], links->sets[1]};
    for (int kind = 0; kind < 2 && !links->rows.empty() && below != std::string::npos; kind++) {
      std::map<std::string, bool> states = prim_states(links->rows, asset_path(name.substr(below)), kind == 1);
      if (states.empty()) {
        continue;
      }
      const auto [own, made] = own_sets[kind].emplace(SetKey(links->sets[kind], std::move(states)), next[kind]);
      if (made) {
        next[kind]++;
      }
      if (own->second < LIGHT_LINK_SET_MAX) {
        sets[kind] = own->second;
      }
      else {
        LOG_WARNING << "USD proxies: more than " << LIGHT_LINK_SET_MAX << " light linking sets, " << name
                    << " keeps its proxy's";
      }
    }
    object->set_receiver_light_set(sets[0]);
    object->set_blocker_shadow_set(sets[1]);
    if (object->is_modified()) {
      if (prototypes.count(object)) {
        expansion->tag_update(scene); /* placed again from it, with its sets */
      }
      else {
        object->tag_update(scene);
      }
      changed = true;
    }
  }

  for (Object *light : has_links || had_links ? other_objects : std::vector<Object *>()) {
    const std::string &name = light->name.string();
    if (!linked_lights.count(name) && light->get_light_set_membership() == LIGHT_LINK_MASK_ALL &&
        light->get_shadow_set_membership() == LIGHT_LINK_MASK_ALL)
    {
      continue;
    }
    std::array<uint64_t, 2> memberships = light_memberships(b_depsgraph, name);
    const std::array<uint64_t, 2> blender_memberships = memberships;
    for (int kind = 0; kind < 2; kind++) {
      uint64_t &membership = memberships[kind];
      if (including[kind].count(name) && (membership & 1)) {
        membership = 0; /* Its includes are inside proxies only. */
      }
      const uint64_t blender_sets = membership;
      for (const auto &[key, set] : own_sets[kind]) {
        if (set >= LIGHT_LINK_SET_MAX) {
          continue;
        }
        const auto state = key.second.find(name);
        const bool reached = state != key.second.end() ? state->second : (blender_sets >> key.first) & 1;
        membership = reached ? membership | (uint64_t(1) << set) : membership & ~(uint64_t(1) << set);
      }
    }
    light->set_light_set_membership(memberships[0]);
    light->set_shadow_set_membership(memberships[1]);
    r_memberships[name] = {blender_memberships[0], blender_memberships[1], memberships[0], memberships[1]};
    if (light->is_modified()) {
      light->tag_update(scene);
      changed = true;
    }
  }
  if (changed) {
    scene->light_manager->tag_update(scene, LightManager::LIGHT_MODIFIED);
  }
  return has_links;
}

/* The last proxy went with prims linked inside it: every light takes Blender's own sets again. */
static void restore_light_links(blender::Depsgraph &b_depsgraph, Scene *scene)
{
  for (Object *light : scene->objects) {
    if (light->get_light_set_membership() == LIGHT_LINK_MASK_ALL &&
        light->get_shadow_set_membership() == LIGHT_LINK_MASK_ALL)
    {
      continue;
    }
    const std::array<uint64_t, 2> memberships = light_memberships(b_depsgraph, light->name.string());
    light->set_light_set_membership(memberships[0]);
    light->set_shadow_set_membership(memberships[1]);
    if (light->is_modified()) {
      light->tag_update(scene);
    }
  }
  scene->light_manager->tag_update(scene, LightManager::LIGHT_MODIFIED);
}

void BlenderSync::sync_usd_stage(blender::Depsgraph &b_depsgraph,
                                 const blender::Scene &b_scene,
                                 const float frame,
                                 const bool final_render)
{
  const std::string identifier = session_ ? proxy_layer_identifier(b_scene, final_render) : "";
  LOG_DEBUG << "USD proxies: session " << (session_ ? "set" : "missing") << ", layer '" << identifier << "'";
  if (identifier.empty()) {
    if (usd_stage_ && usd_stage_->has_prim_links) {
      restore_light_links(b_depsgraph, scene);
    }
    proxy_link_memberships_.clear();
    free_usd_stage();
    return;
  }
  if (usd_stage_ == nullptr || usd_stage_->identifier != identifier) {
    free_usd_stage();
    const PXR_NS::SdfLayerRefPtr layer = PXR_NS::SdfLayer::Find(identifier);
    if (!layer) {
      LOG_WARNING << "USD proxies: no layer " << identifier;
      return;
    }
    usd_stage_ = new UsdStageSync();
    usd_stage_->identifier = identifier;
    usd_stage_->stage_scene = make_unique<HD_CYCLES_NS::HdCyclesStageScene>(
        session_, PXR_NS::UsdStage::Open(layer, PXR_NS::UsdStage::LoadAll));
  }
  const size_t objects_before = scene->objects.size();
  /* USD reports misuse with C++ exceptions (a prim read after it expired: 2026-12-01, a Geometry Nodes scatter of a
   * proxy edited in a Cycles viewport, USD Nodes plan 37 > H14); one escaping here ends Blender. The proxies are
   * dropped instead and made anew from the layer on the next sync. */
  try {
    usd_stage_->stage_scene->sync(frame);
    usd_stage_->has_prim_links = apply_proxy_light_links(b_depsgraph,
                                                         usd_stage_->stage_scene->stage(),
                                                         scene,
                                                         usd_stage_->has_prim_links,
                                                         proxy_link_memberships_);
  }
  catch (const std::exception &error) {
    LOG_WARNING << "USD proxies: sync of " << identifier << " failed, made anew next sync: " << error.what();
    if (usd_stage_->has_prim_links) {
      restore_light_links(b_depsgraph, scene);
    }
    proxy_link_memberships_.clear();
    free_usd_stage();
    return;
  }
  LOG_DEBUG << "USD proxies: synced " << identifier << " at frame " << frame << ", scene objects "
           << objects_before << " -> " << scene->objects.size() << ", geometry " << scene->geometry.size();
}

void BlenderSync::free_usd_stage()
{
  delete usd_stage_;
  usd_stage_ = nullptr;
}

CCL_NAMESPACE_END

#endif
