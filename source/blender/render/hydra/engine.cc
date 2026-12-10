/* SPDX-FileCopyrightText: 2011-2022 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "engine.hh"

#include <pxr/base/plug/plugin.h>
#include <pxr/base/tf/errorMark.h>
#include <pxr/base/plug/registry.h>
#include <pxr/imaging/hd/flatteningSceneIndex.h>
#include <pxr/imaging/hd/renderBuffer.h>
#include <pxr/imaging/hd/rendererPluginRegistry.h>
#include <pxr/imaging/hd/rprim.h>
#include <pxr/imaging/hdSt/renderDelegate.h>
#include <pxr/imaging/hd/legacyTaskFactory.h>
#include <pxr/imaging/hd/legacyTaskSchema.h>
#include <pxr/imaging/hd/retainedDataSource.h>
#include <pxr/imaging/hdsi/extComputationPrimvarPruningSceneIndex.h>
#include <pxr/imaging/hdx/selectionTask.h>
#include <pxr/imaging/hdx/tokens.h>
#include <pxr/imaging/hgi/tokens.h>
#include <pxr/usd/usdGeom/tokens.h>
#include <pxr/usd/usdUtils/stageCache.h>
#include <pxr/usdImaging/usdImaging/flattenedDataSourceProviders.h>
#include <pxr/usdImaging/usdImaging/materialBindingsResolvingSceneIndex.h>

#include "BKE_context.hh"

#include "BLI_time.hh"

#include "GPU_context.hh"

#include "DEG_depsgraph_query.hh"

#include "RE_engine.h"

#include "CLG_log.h"

namespace blender::render::hydra {

CLG_LOGREF_DECLARE_GLOBAL(LOG_HYDRA_RENDER, "hydra.render");

Engine::Engine(RenderEngine *bl_engine,
               const std::string &render_delegate_name,
               const pxr::HdRenderSettingsMap &delegate_settings)
    : render_delegate_name_(render_delegate_name), bl_engine_(bl_engine)
{
  pxr::HdRendererPluginRegistry &registry = pxr::HdRendererPluginRegistry::GetInstance();

  pxr::TF_PY_ALLOW_THREADS_IN_SCOPE();

  pxr::HdDriverVector hd_drivers;
  if (bl_engine->type->flag & RE_USE_GPU_CONTEXT) {
    pxr::TfToken hgi_token;
    switch (GPU_backend_get_type()) {
      case GPU_BACKEND_METAL:
        hgi_token = pxr::TfToken("Metal");
        break;
      case GPU_BACKEND_OPENGL:
        hgi_token = pxr::TfToken("OpenGL");
        break;
      case GPU_BACKEND_VULKAN:
        hgi_token = pxr::TfToken("Vulkan");
        break;
      case GPU_BACKEND_NONE:
      case GPU_BACKEND_ANY:
        /* When pxr::Hgi::CreateNamedHgi is called with an empty token it will select the default
         * platform Hgi. */
        break;
    }
    hgi_ = pxr::Hgi::CreateNamedHgi(hgi_token);
    hgi_driver_.name = pxr::HgiTokens->renderDriver;
    hgi_driver_.driver = pxr::VtValue(hgi_.get());

    hd_drivers.push_back(&hgi_driver_);
  }
  render_delegate_ = registry.CreateRenderDelegate(pxr::TfToken(render_delegate_name_),
                                                  delegate_settings);

  if (!render_delegate_) {
    throw std::runtime_error("Cannot create render delegate: " + render_delegate_name_);
  }

  {
    /* USDNODES: once a #UsdImagingGLEngine exists in the process (USD Nodes' Live draws with one
     * from Python), USD 26.08 runs its scene index callback for every renderer's render index and
     * posts a coding error for one it did not make ("Did not find appSceneIndices instance for"),
     * handing the scene index back unchanged. Ours is not its own: that error is dropped, any
     * other is reported when the mark ends. */
    const pxr::TfErrorMark mark;
    render_index_.reset(pxr::HdRenderIndex::New(render_delegate_.Get(), hd_drivers));
    pxr::TfDiagnosticMgr &diagnostics = pxr::TfDiagnosticMgr::GetInstance();
    for (auto error = mark.GetBegin(); error != diagnostics.GetErrorEnd();) {
      error = error->GetCommentary().find("Did not find appSceneIndices instance") != std::string::npos ?
                  diagnostics.EraseError(error) :
                  std::next(error);
    }
  }
  free_camera_delegate_ = std::make_unique<io::hydra::CameraDelegate>(
      render_index_.get(), pxr::SdfPath::AbsoluteRootPath().AppendElementString("freeCamera"));

  /* Tasks are exposed as task prims through a retained scene index. */
  const bool needs_prefixing = false;
  task_scene_index_ = pxr::HdRetainedSceneIndex::New();
  render_index_->InsertSceneIndex(
      task_scene_index_, pxr::SdfPath::AbsoluteRootPath(), needs_prefixing);

  if (bl_engine->type->flag & RE_USE_GPU_CONTEXT && GPU_backend_get_type() == GPU_BACKEND_OPENGL) {
    render_task_delegate_ = std::make_unique<GPURenderTaskDelegate>(
        render_index_.get(),
        task_scene_index_,
        pxr::SdfPath::AbsoluteRootPath().AppendElementString("renderTask"));
  }
  else {
    render_task_delegate_ = std::make_unique<RenderTaskDelegate>(
        render_index_.get(),
        task_scene_index_,
        pxr::SdfPath::AbsoluteRootPath().AppendElementString("renderTask"));
  }
  render_task_delegate_->set_camera(free_camera_delegate_->GetCameraId());

  if (render_delegate_name_ == "HdStormRendererPlugin") {
    light_tasks_delegate_ = std::make_unique<LightTasksDelegate>(
        render_index_.get(),
        task_scene_index_,
        pxr::SdfPath::AbsoluteRootPath().AppendElementString("lightTasks"));
    light_tasks_delegate_->set_camera(free_camera_delegate_->GetCameraId());
    pick_task_delegate_ = std::make_unique<PickTaskDelegate>(
        render_index_.get(),
        task_scene_index_,
        pxr::SdfPath::AbsoluteRootPath().AppendElementString("pickTask"));
  }

  engine_ = std::make_unique<pxr::HdEngine>();

  if (pick_task_delegate_) {
    /* USDNODES: Storm's selection highlight. The task hands the render task the selected prims of
     * the scene indices (kept stages mark theirs, #selection_set), which Storm tints. */
    pxr::HdxSelectionTaskParams params;
    params.enableSelectionHighlight = true;
    params.enableLocateHighlight = false;
    params.occludedSelectionOpacity = 0.5f;
    /* Blender's selection orange; its alpha is how much of it covers the surface. */
    params.selectionColor = pxr::GfVec4f(1.0f, 0.6f, 0.15f, 0.5f);
    params.locateColor = pxr::GfVec4f(0.0f);
    selection_task_id_ = pxr::SdfPath::AbsoluteRootPath().AppendElementString("selectionTask");
    pxr::HdContainerDataSourceHandle task_ds =
        pxr::HdLegacyTaskSchema::Builder()
            .SetFactory(
                pxr::HdRetainedTypedSampledDataSource<pxr::HdLegacyTaskFactorySharedPtr>::New(
                    pxr::HdMakeLegacyTaskFactory<pxr::HdxSelectionTask>()))
            .SetParameters(
                pxr::HdRetainedTypedSampledDataSource<pxr::HdxSelectionTaskParams>::New(params))
            .Build();
    task_scene_index_->AddPrims({{selection_task_id_,
                                  pxr::HdPrimTypeTokens->task,
                                  pxr::HdRetainedContainerDataSource::New(
                                      pxr::HdLegacyTaskSchema::GetSchemaToken(), task_ds)}});
    selection_tracker_ = std::make_shared<pxr::HdxSelectionTracker>();
    engine_->SetTaskContextData(pxr::HdxTokens->selectionState,
                                pxr::VtValue(selection_tracker_));
  }
}

void Engine::sync(Depsgraph *depsgraph, bContext *context)
{
  depsgraph_ = depsgraph;
  context_ = context;
  scene_ = DEG_get_evaluated_scene(depsgraph);

  const bool use_materialx = bl_engine_->type->flag & RE_USE_MATERIALX;

  /* USDNODES: kept stages follow the scene's frame and take their edits; alone unless the add-on
   * asked for Blender's scene beside them. */
  /* USDNODES: kept for a stage set between syncs, which must not read #scene_: a final render forgets it, a file
   * load frees it (plan 37 > E11). */
  scene_time_ = double(scene_->r.cfra) + double(scene_->r.subframe);
  has_scene_time_ = true;
  for (auto &item : stages_) {
    item.second->set_scene_time(scene_time_);
    item.second->apply_pending_updates();
  }
  if (!show_blender_scene_) {
    if (hydra_scene_index_) {
      hydra_scene_index_->clear();
    }
    usd_scene_delegate_.reset();
  }
  else if (scene_->hydra.export_method == SCE_HYDRA_EXPORT_HYDRA) {
    /* Fast path. */
    usd_scene_delegate_.reset();

    if (!hydra_scene_index_) {
      hydra_scene_index_path_ = pxr::SdfPath::AbsoluteRootPath().AppendElementString("scene");
      hydra_scene_index_ = std::make_unique<io::hydra::HydraSceneIndex>(
          hydra_scene_index_path_, render_delegate_.Get(), use_materialx);
      const bool needs_prefixing = false;
      pxr::HdSceneIndexBaseRefPtr filtered = hydra_scene_index_->retained();
      filtered = pxr::HdSiExtComputationPrimvarPruningSceneIndex::New(filtered);
      filtered = pxr::HdFlatteningSceneIndex::New(filtered,
                                                  pxr::UsdImagingFlattenedDataSourceProviders());
      filtered = pxr::UsdImagingMaterialBindingsResolvingSceneIndex::New(filtered, nullptr);
      render_index_->InsertSceneIndex(filtered, hydra_scene_index_path_, needs_prefixing);
    }
    hydra_scene_index_->populate(depsgraph, context ? CTX_wm_view3d(context) : nullptr);
  }
  else {
    /* Slow USD export for reference. */
    if (hydra_scene_index_) {
      hydra_scene_index_->clear();
    }

    if (!usd_scene_delegate_) {
      pxr::SdfPath scene_path = pxr::SdfPath::AbsoluteRootPath().AppendElementString("usd_scene");
      usd_scene_delegate_ = std::make_unique<io::hydra::USDSceneIndex>(
          render_index_.get(), scene_path, use_materialx);
    }
    usd_scene_delegate_->populate(depsgraph);
  }
  free_camera_delegate_->sync(camera_object());
}

void Engine::set_render_setting(const std::string &key, const pxr::VtValue &val)
{
  render_delegate_->SetRenderSetting(pxr::TfToken(key), val);
}

bool Engine::stage_set(const std::string &key,
                       const long stage_cache_id,
                       const pxr::GfMatrix4d *root_matrix,
                       const bool show_blender_scene,
                       const bool draw_modes)
{
  /* Python's `pxr` and Blender share one USD library, so a stage an add-on put into the stage
   * cache is the same object here. */
  pxr::UsdStageRefPtr stage = pxr::UsdUtilsStageCache::Get().Find(
      pxr::UsdStageCache::Id::FromLongInt(stage_cache_id));
  if (!stage) {
    return false;
  }
  auto it = stages_.find(key);
  if (it == stages_.end() || it->second->stage() != stage ||
      it->second->draw_modes() != draw_modes)
  {
    /* The old one goes first: two scene indices of one prefix must not be in the render index. */
    std::optional<StageScene::State> kept;
    if (it != stages_.end()) {
      kept = it->second->state();
      stages_.erase(it);
    }
    /* A valid identifier of the key, and the key's hash: "a-b" and "a_b" made one prefix (plan 37 > E11). */
    const pxr::SdfPath prefix = pxr::SdfPath::AbsoluteRootPath().AppendElementString(
        pxr::TfMakeValidIdentifier("stage_" + key) +
        pxr::TfStringPrintf("_%08x", unsigned(std::hash<std::string>{}(key) & 0xffffffffu)));
    std::unique_ptr<StageScene> made = std::make_unique<StageScene>(
        render_index_.get(), stage, prefix, draw_modes);
    if (kept) {
      made->set_state(*kept);
    }
    else if (has_scene_time_) {
      made->set_scene_time(scene_time_);
    }
    it = stages_.emplace(key, std::move(made)).first;
  }
  if (root_matrix) {
    it->second->set_root_transform(*root_matrix);
  }
  show_blender_scene_ = show_blender_scene;
  if (!show_blender_scene_) {
    if (hydra_scene_index_) {
      hydra_scene_index_->clear();
    }
    usd_scene_delegate_.reset();
  }
  return true;
}

void Engine::stage_remove(const std::string &key)
{
  stages_.erase(key);
  if (stages_.empty()) {
    /* Blender's scene again, from the next sync on. */
    show_blender_scene_ = true;
  }
}

bool Engine::stage_time(const std::string &key, const double time_code)
{
  auto it = stages_.find(key);
  if (it == stages_.end()) {
    return false;
  }
  it->second->set_time(time_code);
  return true;
}

bool Engine::stage_lights(const std::string &key, const bool enabled)
{
  auto it = stages_.find(key);
  if (it == stages_.end()) {
    return false;
  }
  it->second->set_lights(enabled);
  return true;
}

void Engine::set_repr(const std::string &repr)
{
  if (render_task_delegate_) {
    render_task_delegate_->set_repr(pxr::TfToken(repr));
  }
}

void Engine::set_render_tags(const pxr::TfTokenVector &tags)
{
  if (render_task_delegate_) {
    render_task_delegate_->set_render_tags(tags);
  }
  if (pick_task_delegate_) {
    pick_task_delegate_->set_render_tags(tags);
  }
}

void Engine::set_headlight(const bool enabled)
{
  if (light_tasks_delegate_) {
    light_tasks_delegate_->set_headlight(enabled);
  }
}

bool Engine::stage_shares(const std::string &key, const std::map<pxr::SdfPath, double> &shares)
{
  auto it = stages_.find(key);
  if (it == stages_.end()) {
    return false;
  }
  it->second->set_shares(shares);
  return true;
}

bool Engine::selection_set(const std::string &key, const pxr::SdfPathVector &paths)
{
  auto it = stages_.find(key);
  if (it == stages_.end()) {
    return false;
  }
  it->second->set_selection(paths);
  return true;
}

bool Engine::pick(const pxr::GfMatrix4d &view,
                  const pxr::GfMatrix4d &projection,
                  const int x,
                  const int y,
                  const int width,
                  const int height,
                  PickResult &r_result)
{
  if (width < 1 || height < 1) {
    return false;
  }
  if (pick_ids_) {
    pick_ids_time_ = BLI_time_now_seconds();
  }
  pxr::HdxPickHit hit;
  if (!pick_task_delegate_) {
    if (!pick_from_ids(x, y, width, height, hit)) {
      return false;
    }
  }
  else {
    stages_apply_pending_updates();

    /* The camera narrowed to the pixel: its centre moved to the origin of the image plane, then
     * that plane scaled so that the pick image covers a few pixels around it. */
    const double centre_x = 2.0 * (double(x) + 0.5) / double(width) - 1.0;
    const double centre_y = 2.0 * (double(y) + 0.5) / double(height) - 1.0;
    const double pick_pixels = 5.0;
    pxr::GfMatrix4d narrow(1.0);
    narrow.SetTranslate(pxr::GfVec3d(-centre_x, -centre_y, 0.0));
    pxr::GfMatrix4d scale(1.0);
    scale.SetScale(pxr::GfVec3d(double(width) / pick_pixels, double(height) / pick_pixels, 1.0));

    if (!pick_task_delegate_->pick(engine_.get(), view, projection * narrow * scale, hit)) {
      return false;
    }
  }
  r_result.render_path = hit.objectId.GetString();
  /* Storm gives 0 for a prim that is no instance. */
  r_result.instance_index = hit.instancerId.IsEmpty() ? -1 : hit.instanceIndex;
  r_result.depth = hit.normalizedDepth;
  r_result.key.clear();
  r_result.path = r_result.render_path;
  for (const auto &item : stages_) {
    if (hit.objectId.HasPrefix(item.second->prefix())) {
      r_result.key = item.first;
      /* The prim as its stage names it; an instance has no prim of its own in the render index. */
      const pxr::HdxPrimOriginInfo origin = pxr::HdxPrimOriginInfo::FromPickHit(
          render_index_.get(), hit);
      const pxr::SdfPath scene_path = origin.GetFullPath();
      r_result.instancers.clear();
      for (const auto &level : origin.ComputeInstancerContext()) {
        r_result.instancers.append({level.first.GetString(), level.second});
      }
      r_result.path = scene_path.IsEmpty() ? hit.objectId
                                                 .ReplacePrefix(item.second->prefix(),
                                                                pxr::SdfPath::AbsoluteRootPath())
                                                 .GetString() :
                                             scene_path.GetString();
      break;
    }
  }
  return true;
}

void Engine::set_viewport_aovs(Vector<std::pair<std::string, pxr::TfToken>> aovs)
{
  viewport_aovs_ = std::move(aovs);
}

bool Engine::pick_ids_enable()
{
  if (pick_task_delegate_) {
    return true; /* Storm has its pick task. */
  }
  const bool were = pick_ids_;
  pick_ids_ = true;
  pick_ids_time_ = BLI_time_now_seconds();
  return were;
}

bool Engine::pick_from_ids(const int x,
                           const int y,
                           const int width,
                           const int height,
                           pxr::HdxPickHit &r_hit)
{
  pxr::HdRenderBuffer *prim_ids = render_task_delegate_->get_aov_buffer(pxr::HdAovTokens->primId);
  if (prim_ids == nullptr || prim_ids->GetFormat() != pxr::HdFormatInt32 ||
      prim_ids->GetWidth() < 1 || prim_ids->GetHeight() < 1)
  {
    return false;
  }
  /* The image covers the render border of the view it was drawn for, maybe at a lower resolution: a click outside
   * the border hits nothing (USD Nodes plan 37 > E8: it hit what the border's pixels held). */
  double left = 0.0, bottom = 0.0, right = width, top = height;
  if (drawn_border_ && drawn_size_[0] == width && drawn_size_[1] == height) {
    left = (*drawn_border_)[0];
    bottom = (*drawn_border_)[1];
    right = (*drawn_border_)[2];
    top = (*drawn_border_)[3];
  }
  if (x < left || x >= right || y < bottom || y >= top) {
    return false;
  }
  const auto pixel = [&](pxr::HdRenderBuffer *buffer) {
    const size_t column = std::min(size_t(buffer->GetWidth() - 1),
                                   size_t((x - left) / (right - left) * buffer->GetWidth()));
    const size_t row = std::min(size_t(buffer->GetHeight() - 1),
                                size_t((y - bottom) / (top - bottom) * buffer->GetHeight()));
    return row * buffer->GetWidth() + column;
  };
  const int prim_id = static_cast<const int32_t *>(prim_ids->Map())[pixel(prim_ids)];
  prim_ids->Unmap();
  if (prim_id < 0) {
    return false;
  }
  r_hit.objectId = render_index_->GetRprimPathFromPrimId(prim_id);
  if (r_hit.objectId.IsEmpty()) {
    return false;
  }
  if (const pxr::HdRprim *rprim = render_index_->GetRprim(r_hit.objectId)) {
    r_hit.instancerId = rprim->GetInstancerId();
  }
  r_hit.instanceIndex = 0;
  pxr::HdRenderBuffer *instance_ids = render_task_delegate_->get_aov_buffer(
      pxr::HdAovTokens->instanceId);
  if (instance_ids && instance_ids->GetFormat() == pxr::HdFormatInt32) {
    r_hit.instanceIndex = std::max(
        0, static_cast<const int32_t *>(instance_ids->Map())[pixel(instance_ids)]);
    instance_ids->Unmap();
  }
  r_hit.normalizedDepth = 1.0f;
  pxr::HdRenderBuffer *depth = render_task_delegate_->get_aov_buffer(pxr::HdAovTokens->depth);
  if (depth && depth->GetFormat() == pxr::HdFormatFloat32) {
    r_hit.normalizedDepth = static_cast<const float *>(depth->Map())[pixel(depth)];
    depth->Unmap();
  }
  return true;
}

void Engine::stages_apply_pending_updates()
{
  for (auto &item : stages_) {
    item.second->apply_pending_updates();
  }
}

float Engine::renderer_percent_done()
{
  pxr::VtDictionary render_stats = render_delegate_->GetRenderStats();
  auto it = render_stats.find("percentDone");
  if (it == render_stats.end()) {
    return 0.0f;
  }
  return float(it->second.UncheckedGet<double>());
}

pxr::HdTaskSharedPtrVector Engine::tasks()
{
  pxr::HdTaskSharedPtrVector res;
  if (light_tasks_delegate_) {
    if (scene_->r.alphamode != R_ALPHAPREMUL) {
#ifndef __APPLE__
      /* TODO: Temporary disable skydome task for MacOS due to crash with error:
       * Failed to create pipeline state, error depthAttachmentPixelFormat is not valid
       * and shader writes to depth */
      res.push_back(light_tasks_delegate_->skydome_task());
#endif
    }
    res.push_back(light_tasks_delegate_->simple_task());
  }
  /* USDNODES: every frame, also with nothing selected: left out once the selection was emptied, the task never
   * handed Storm the empty selection, and the last one stayed tinted (seen on MaterialX surfaces, 2026-12-06). With
   * nothing selected it has nothing to do. */
  if (selection_tracker_) {
    res.push_back(render_index_->GetTask(selection_task_id_));
  }
  res.push_back(render_task_delegate_->task());
  return res;
}

}  // namespace blender::render::hydra
