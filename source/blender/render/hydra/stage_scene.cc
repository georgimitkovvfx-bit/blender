/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/* USDNODES: see stage_scene.hh. */

#include "stage_scene.hh"

#include <pxr/imaging/hd/lightSchema.h>
#include <pxr/imaging/hd/retainedDataSource.h>
#include <pxr/imaging/hd/tokens.h>
#include <pxr/usdImaging/usdImaging/sceneIndices.h>

namespace blender::render::hydra {

StageScene::StageScene(pxr::HdRenderIndex *render_index,
                       const pxr::UsdStageRefPtr &stage,
                       const pxr::SdfPath &prefix,
                       const bool draw_modes)
    : render_index_(render_index), stage_(stage), prefix_(prefix), draw_modes_(draw_modes)
{
  pxr::UsdImagingCreateSceneIndicesInfo info;
  info.stage = stage_;
  info.addDrawModeSceneIndex = draw_modes_;
  info.overridesSceneIndexCallback = [this](const pxr::HdSceneIndexBaseRefPtr &input) {
    root_overrides_ = pxr::UsdImagingRootOverridesSceneIndex::New(input);
    samples_ = pxr::BlenderSampleSceneIndex::New(root_overrides_);
    return pxr::HdSceneIndexBaseRefPtr(samples_);
  };
  const pxr::UsdImagingSceneIndices indices = pxr::UsdImagingCreateSceneIndices(info);
  stage_scene_index_ = indices.stageSceneIndex;
  selection_scene_index_ = indices.selectionSceneIndex;
  pxr::TfTokenVector light_types = pxr::HdLightPrimTypeTokens();
  light_types.push_back(pxr::HdPrimTypeTokens->light);
  light_pruning_ = pxr::HdsiPrimTypePruningSceneIndex::New(
      indices.finalSceneIndex,
      pxr::HdRetainedContainerDataSource::New(
          pxr::HdsiPrimTypePruningSceneIndexTokens->primTypes,
          pxr::HdRetainedTypedSampledDataSource<pxr::TfTokenVector>::New(light_types)));
  light_pruning_->SetEnabled(false);
  final_scene_index_ = light_pruning_;
  /* Prefixed, so that several stages and Blender's own scene never share a path. */
  render_index_->InsertSceneIndex(final_scene_index_, prefix_);
}

StageScene::~StageScene()
{
  render_index_->RemoveSceneIndex(final_scene_index_);
}

void StageScene::set_root_transform(const pxr::GfMatrix4d &matrix)
{
  state_.root_transform = matrix;
  if (root_overrides_) {
    root_overrides_->SetRootTransform(matrix);
  }
}

void StageScene::set_time(const double time_code)
{
  time_is_set_ = true;
  state_.time = time_code;
  stage_scene_index_->SetTime(pxr::UsdTimeCode(time_code));
}

void StageScene::set_scene_time(const double time_code)
{
  state_.scene_time = time_code;
  if (!time_is_set_) {
    stage_scene_index_->SetTime(pxr::UsdTimeCode(time_code));
  }
}

void StageScene::set_lights(const bool enabled)
{
  state_.lights = enabled;
  light_pruning_->SetEnabled(!enabled);
}

void StageScene::set_selection(const pxr::SdfPathVector &paths)
{
  state_.selection = paths;
  if (!selection_scene_index_) {
    return;
  }
  selection_scene_index_->ClearSelection();
  for (const pxr::SdfPath &path : paths) {
    selection_scene_index_->AddSelection(path);
  }
}

void StageScene::set_shares(const std::map<pxr::SdfPath, double> &shares)
{
  state_.shares = shares;
  if (samples_) {
    samples_->set_shares(shares);
  }
}

void StageScene::apply_pending_updates()
{
  stage_scene_index_->ApplyPendingUpdates();
}

void StageScene::set_state(const State &state)
{
  if (state.root_transform) {
    set_root_transform(*state.root_transform);
  }
  set_scene_time(state.scene_time);
  if (state.time) {
    set_time(*state.time);
  }
  set_lights(state.lights);
  if (!state.selection.empty()) {
    set_selection(state.selection);
  }
  if (!state.shares.empty()) {
    set_shares(state.shares);
  }
}

}  // namespace blender::render::hydra
