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
 * one layer per thread). */

#include "blender/sync.h"

#ifdef WITH_CYCLES_USD_STAGE

#  include "hydra/stage_scene.h"

#  include "util/log.h"
#  include "util/unique_ptr.h"

#  include "BKE_idprop.hh"
#  include "DNA_scene_types.h"

#  include <pxr/usd/sdf/layer.h>
#  include <pxr/usd/usd/stage.h>

CCL_NAMESPACE_BEGIN

struct UsdStageSync {
  std::string identifier;
  unique_ptr<HD_CYCLES_NS::HdCyclesStageScene> stage_scene;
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

void BlenderSync::sync_usd_stage(const blender::Scene &b_scene, const float frame, const bool final_render)
{
  const std::string identifier = session_ ? proxy_layer_identifier(b_scene, final_render) : "";
  LOG_DEBUG << "USD proxies: session " << (session_ ? "set" : "missing") << ", layer '" << identifier << "'";
  if (identifier.empty()) {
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
  usd_stage_->stage_scene->sync(frame);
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
