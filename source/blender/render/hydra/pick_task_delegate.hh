/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/* USDNODES: Storm's pick task as a task prim (USD Nodes plan 29 › C, ADR 0085): which prim, and
 * which of its instances, is under a pixel. Only Storm has it; other render delegates are picked
 * from their id AOVs. */

#include <pxr/base/gf/matrix4d.h>
#include <pxr/imaging/hd/engine.h>
#include <pxr/imaging/hd/renderIndex.h>
#include <pxr/imaging/hd/retainedSceneIndex.h>
#include <pxr/imaging/hdx/pickTask.h>

namespace blender::render::hydra {

class PickTaskDelegate {
 private:
  pxr::HdRenderIndex *render_index_;
  pxr::HdRetainedSceneIndexRefPtr task_scene_index_;
  pxr::SdfPath task_id_;

 public:
  PickTaskDelegate(pxr::HdRenderIndex *render_index,
                   pxr::HdRetainedSceneIndexRefPtr task_scene_index,
                   pxr::SdfPath const &task_id);

  /* USDNODES: the render tags (USD purposes) picked: those the viewport draws (plan 29 > H). */
  void set_render_tags(const pxr::TfTokenVector &render_tags);

  /**
   * The hit nearest to the centre of the frustum `view` and `projection` describe (a few pixels
   * around the picked one); false when nothing is there.
   */
  bool pick(pxr::HdEngine *engine,
            const pxr::GfMatrix4d &view,
            const pxr::GfMatrix4d &projection,
            pxr::HdxPickHit &r_hit);
};

}  // namespace blender::render::hydra
