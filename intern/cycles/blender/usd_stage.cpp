/* SPDX-FileCopyrightText: 2026 USD Nodes
 *
 * SPDX-License-Identifier: Apache-2.0 */

/* USD proxies in Cycles (USD Nodes ADR 0087 › F2, plan 29): the scene's ID property `usdnodes_proxy_layer` names an
 * in-memory USD layer the USD Nodes add-on keeps (every proxy empty a payload with its transform). Blender's Python
 * `pxr` and Blender share one USD library, so the layer is found by its identifier; its stage is synced into this
 * session's scene through the Hydra delegate in embedded mode, after Blender's own objects. Blender's world, camera,
 * integrator and light sets stay Blender's. */

#include "blender/sync.h"

#ifdef WITH_CYCLES_USD_STAGE

#  include "hydra/stage_scene.h"

#  include "util/log.h"
#  include "util/unique_ptr.h"

#  include "BKE_idprop.hh"
#  include "DNA_scene_types.h"

#  include <pxr/usd/sdf/layer.h>
#  include <pxr/usd/usd/primRange.h>
#  include <pxr/usd/usd/stage.h>
#  include <pxr/usd/usdGeom/gprim.h>

CCL_NAMESPACE_BEGIN

struct UsdStageSync {
  std::string identifier;
  unique_ptr<HD_CYCLES_NS::HdCyclesStageScene> stage_scene;
};

static std::string proxy_layer_identifier(const blender::Scene &b_scene)
{
  const blender::IDProperty *group = b_scene.id.properties;
  const blender::IDProperty *prop = group ? blender::IDP_GetPropertyFromGroup(group, "usdnodes_proxy_layer") :
                                            nullptr;
  if (prop == nullptr || prop->type != blender::IDP_STRING) {
    return "";
  }
  return static_cast<const char *>(prop->data.pointer);
}

void BlenderSync::sync_usd_stage(const blender::Scene &b_scene, const float frame)
{
  const std::string identifier = session_ ? proxy_layer_identifier(b_scene) : "";
  LOG_INFO << "USD proxies: session " << (session_ ? "set" : "missing") << ", layer '" << identifier << "'";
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
  {
    size_t prims = 0, instances = 0, gprims = 0;
    for (const PXR_NS::UsdPrim &prim : usd_stage_->stage_scene->stage()->Traverse(PXR_NS::UsdTraverseInstanceProxies())) {
      prims++;
      instances += prim.IsInstance();
      gprims += prim.IsA<PXR_NS::UsdGeomGprim>();
    }
    LOG_INFO << "USD proxies: stage prims " << prims << ", instances " << instances << ", gprims " << gprims;
  }
  usd_stage_->stage_scene->sync(frame);
  LOG_INFO << "USD proxies: synced " << identifier << " at frame " << frame << ", scene objects "
           << objects_before << " -> " << scene->objects.size() << ", geometry " << scene->geometry.size();
}

void BlenderSync::free_usd_stage()
{
  delete usd_stage_;
  usd_stage_ = nullptr;
}

CCL_NAMESPACE_END

#endif
