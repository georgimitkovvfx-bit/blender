/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include <map>
#include <optional>

/* USDNODES: a USD stage kept by an add-on, imaged in the engine's render index (USD Nodes plan 29 ›
 * A, ADR 0085). The stage is not exported from the depsgraph and is never rebuilt: the add-on
 * edits it and USD's change notices update only what changed. */

#include <pxr/base/gf/matrix4d.h>
#include <pxr/imaging/hd/renderIndex.h>
#include <pxr/imaging/hd/sceneIndex.h>
#include <pxr/imaging/hdsi/primTypePruningSceneIndex.h>
#include <pxr/usd/usd/stage.h>
#include <pxr/usdImaging/usdImaging/rootOverridesSceneIndex.h>
#include <pxr/usdImaging/usdImaging/selectionSceneIndex.h>
#include <pxr/usdImaging/usdImaging/stageSceneIndex.h>

#include "sample_scene_index.hh"

namespace blender::render::hydra {

class StageScene {
 private:
  pxr::HdRenderIndex *render_index_;
  pxr::UsdStageRefPtr stage_;
  pxr::SdfPath prefix_;
  pxr::UsdImagingStageSceneIndexRefPtr stage_scene_index_;
  pxr::UsdImagingRootOverridesSceneIndexRefPtr root_overrides_;
  pxr::BlenderSampleSceneIndexRefPtr samples_;
  pxr::UsdImagingSelectionSceneIndexRefPtr selection_scene_index_;
  /* The stage's lights left out of this engine's render index (a viewport's look, plan 29 > H). */
  pxr::HdsiPrimTypePruningSceneIndexRefPtr light_pruning_;
  pxr::HdSceneIndexBaseRefPtr final_scene_index_;
  bool draw_modes_;
  bool time_is_set_ = false;

 public:
  /** USDNODES: what was set, for a stage that replaces this one under the same key: lost before (USD Nodes plan 37
   * > E11). */
  struct State {
    std::optional<pxr::GfMatrix4d> root_transform;
    std::optional<double> time;
    double scene_time = 0.0;
    bool lights = true;
    pxr::SdfPathVector selection;
    std::map<pxr::SdfPath, double> shares;
  };

 private:
  State state_;

 public:
  /** The stage's prims appear in the render index below `prefix`. Without `draw_modes` USD's model
   * draw modes are ignored: prims drawn as boxes for one renderer are full geometry here. */
  StageScene(pxr::HdRenderIndex *render_index,
             const pxr::UsdStageRefPtr &stage,
             const pxr::SdfPath &prefix,
             bool draw_modes);
  ~StageScene();

  const pxr::UsdStageRefPtr &stage() const
  {
    return stage_;
  }

  bool draw_modes() const
  {
    return draw_modes_;
  }

  /** Where the stage's prims are in the render index. */
  const pxr::SdfPath &prefix() const
  {
    return prefix_;
  }

  /** Applied above the stage's root: the host's up axis and units. */
  void set_root_transform(const pxr::GfMatrix4d &matrix);

  /** A time code set by the add-on; until then the scene's frame is used (#set_scene_time). */
  void set_time(double time_code);
  void set_scene_time(double time_code);

  /** Whether this engine renders the stage's lights (all are, until set). */
  void set_lights(bool enabled);

  /** The prims the renderer highlights (their paths in the stage); none clears it. */
  void set_selection(const pxr::SdfPathVector &paths);

  /** Point instancers drawn in part by this engine: their paths in the stage, and the share. */
  void set_shares(const std::map<pxr::SdfPath, double> &shares);

  /** UsdImaging queues the stage's change notices: this applies them, before each render. */
  void apply_pending_updates();

  const State &state() const
  {
    return state_;
  }
  /** USDNODES: \a state set again (a replaced stage's). */
  void set_state(const State &state);
};

}  // namespace blender::render::hydra
