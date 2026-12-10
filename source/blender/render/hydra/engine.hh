/* SPDX-FileCopyrightText: 2011-2022 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include <map>
#include <set>
#include <memory>
#include <optional>
#include <string>

#include <pxr/base/gf/vec2i.h>
#include <pxr/base/gf/vec4i.h>
#include <pxr/imaging/hd/driver.h>
#include <pxr/imaging/hd/engine.h>
#include <pxr/imaging/hd/pluginRenderDelegateUniqueHandle.h>
#include <pxr/imaging/hd/retainedSceneIndex.h>
#include <pxr/imaging/hdx/selectionTracker.h>
#include <pxr/imaging/hgi/hgi.h>
#include <pxr/usd/usd/stage.h>
#include <pxr/usdImaging/usdImaging/delegate.h>

#include "hydra/camera_delegate.hh"
#include "hydra/scene_index.hh"
#include "hydra/settings.hh"
#include "hydra/usd_scene_index.hh"

#include "light_tasks_delegate.hh"
#include "pick_task_delegate.hh"
#include "render_task_delegate.hh"
#include "stage_scene.hh"

struct CLG_LogRef;

namespace blender {

struct bContext;
struct Object;
struct RenderEngine;

namespace render::hydra {

extern CLG_LogRef *LOG_HYDRA_RENDER;

class Engine {
 protected:
  std::string render_delegate_name_;
  RenderEngine *bl_engine_ = nullptr;
  Depsgraph *depsgraph_ = nullptr;
  bContext *context_ = nullptr;
  Scene *scene_ = nullptr;

  /* The order is important due to deletion order */
  pxr::HgiUniquePtr hgi_;
  pxr::HdDriver hgi_driver_;
  pxr::HdPluginRenderDelegateUniqueHandle render_delegate_;
  std::unique_ptr<pxr::HdRenderIndex> render_index_;

  std::unique_ptr<io::hydra::CameraDelegate> free_camera_delegate_;
  std::unique_ptr<io::hydra::HydraSceneIndex> hydra_scene_index_;
  pxr::SdfPath hydra_scene_index_path_;
  std::unique_ptr<io::hydra::USDSceneIndex> usd_scene_delegate_;

  pxr::HdRetainedSceneIndexRefPtr task_scene_index_;
  std::unique_ptr<RenderTaskDelegate> render_task_delegate_;
  std::unique_ptr<LightTasksDelegate> light_tasks_delegate_;
  /* USDNODES: the viewport's AOVs written into the viewport compositor's pass textures, by pass name
   * (USD Nodes plan 33 > E2; #ViewportEngine). */
  Vector<std::pair<std::string, pxr::TfToken>> viewport_aovs_;
  /* USDNODES: Storm's pick task (plan 29 › C); null for other render delegates. */
  std::unique_ptr<PickTaskDelegate> pick_task_delegate_;
  /* USDNODES: Storm's selection highlight (plan 29 › C): the task runs while a stage has selected
   * prims. */
  pxr::HdxSelectionTrackerSharedPtr selection_tracker_;
  pxr::SdfPath selection_task_id_;
  std::unique_ptr<pxr::HdEngine> engine_;

  /* USDNODES: stages kept by an add-on, by its key (plan 29 › A). Declared after the render index:
   * they leave it before it is freed. */
  std::map<std::string, std::unique_ptr<StageScene>> stages_;
  bool show_blender_scene_ = true;

 public:
  /* USDNODES: `delegate_settings`, the render delegate's settings when it is made — those it fixes
   * then, as Cycles' device and GPUs (feature "engine_create_settings", USD Nodes plan 29 > I3). */
  Engine(RenderEngine *bl_engine,
         const std::string &render_delegate_name,
         const pxr::HdRenderSettingsMap &delegate_settings = {});
  virtual ~Engine() = default;

  /* USDNODES: the render delegate's settings, as it describes them (feature
   * "render_setting_descriptors", USD Nodes plan 29 > I5). */
  pxr::HdRenderSettingDescriptorList render_setting_descriptors() const
  {
    return render_delegate_->GetRenderSettingDescriptors();
  }

  void sync(Depsgraph *depsgraph, bContext *context);
  virtual void render() = 0;

  virtual void set_render_setting(const std::string &key, const pxr::VtValue &val);

  /* USDNODES: a kept stage (see stage_scene.hh). `stage_set` with a key in use replaces that
   * stage; false when the stage cache has no stage with this id. Without `show_blender_scene` only
   * the stages are rendered; without `draw_modes` model draw modes are ignored. */
  bool stage_set(const std::string &key,
                 long stage_cache_id,
                 const pxr::GfMatrix4d *root_matrix,
                 bool show_blender_scene,
                 bool draw_modes);
  void stage_remove(const std::string &key);
  bool stage_time(const std::string &key, double time_code);
  /* USDNODES: whether a kept stage's lights are rendered (a viewport's look, plan 29 > H); false
   * when there is no stage with this key. */
  bool stage_lights(const std::string &key, bool enabled);
  /* USDNODES: how the viewport's render task draws geometry: a Hydra repr ("smoothHull",
   * "refinedWire", "wireOnSurf", ...). Storm draws them; other render delegates ignore it. */
  void set_repr(const std::string &repr);
  /* USDNODES: the render tags (USD purposes) drawn and picked (plan 29 > H). */
  void set_render_tags(const pxr::TfTokenVector &tags);
  /* USDNODES: a light at the camera (Storm only; plan 29 > H). */
  void set_headlight(bool enabled);

  /* USDNODES: the prims of a kept stage the renderer highlights (plan 29 › C), by their paths in
   * the stage; false when there is no stage with this key. Storm only: other render delegates
   * ignore it. */
  bool selection_set(const std::string &key, const pxr::SdfPathVector &paths);
  /* USDNODES: point instancers of a kept stage drawn in part (#StageScene::set_shares); false when
   * there is no stage with this key. */
  bool stage_shares(const std::string &key, const std::map<pxr::SdfPath, double> &shares);

  /* USDNODES: what is under a pixel (plan 29 › C). `view` and `projection` are the camera's
   * (OpenGL conventions, as USD's matrices: row vectors), `x` / `y` the pixel from the lower left
   * of an image of `width` x `height`. */
  struct PickResult {
    /** The key of the kept stage, empty for a prim of Blender's own scene. */
    std::string key;
    /** The prim's path in its stage (an instance: its path as the stage has it). */
    std::string path;
    /** The path in the render index, for #selection. */
    std::string render_path;
    int instance_index = -1;
    /** Window depth, 0 near to 1 far. */
    float depth = 1.0f;
    /** USDNODES: the instancers the hit is inside, outermost first: (the instancer's path in its
     * stage, the instance's index in it) — a native instance names its instance prim. */
    Vector<std::pair<std::string, int>> instancers;
  };
  bool pick(const pxr::GfMatrix4d &view,
            const pxr::GfMatrix4d &projection,
            int x,
            int y,
            int width,
            int height,
            PickResult &r_result);

  /* USDNODES: render delegates other than Storm are picked from their id AOVs, which they render
   * only when asked: Hydra Cycles keeps two attributes an object for them (about 520 B an
   * instance in its plan 28 › C3), far too much to pay in every viewport of a huge scene. Off until
   * something picks. True when the ids are being rendered already (a pick can be answered). */
  bool pick_ids_enable();
  /* USDNODES: the AOVs a viewport writes into the viewport compositor's passes: (pass name, AOV). */
  void set_viewport_aovs(Vector<std::pair<std::string, pxr::TfToken>> aovs);

 protected:
  bool pick_ids_ = false;
  /* USDNODES: the scene's frame at the last sync (#stage_set between syncs). */
  double scene_time_ = 0.0;
  bool has_scene_time_ = false;
  /* USDNODES: when picking last asked for the id AOVs; unused for #PICK_IDS_IDLE_SECONDS they are dropped. */
  double pick_ids_time_ = 0.0;
  static constexpr double PICK_IDS_IDLE_SECONDS = 30.0;
  /* USDNODES: the part of the view (x1, y1, x2, y2 in pixels of a `drawn_size_` view) the last image covers — a
   * render border; the id AOVs cover only it (USD Nodes plan 37 > E8). Unset: the whole view. */
  std::optional<pxr::GfVec4i> drawn_border_;
  pxr::GfVec2i drawn_size_ = {0, 0};

 private:
  /* USDNODES: the hit at a pixel of the last image's id AOVs (render delegates other than Storm). */
  bool pick_from_ids(int x, int y, int width, int height, pxr::HdxPickHit &r_hit);

 public:

 protected:
  void stages_apply_pending_updates();
  virtual const Object *camera_object() const = 0;

  float renderer_percent_done();
  pxr::HdTaskSharedPtrVector tasks();
  virtual void notify_status(float progress,
                             const std::string &title,
                             const std::string &info) = 0;
};

}  // namespace render::hydra
}  // namespace blender
