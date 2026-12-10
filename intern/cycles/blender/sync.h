/* SPDX-FileCopyrightText: 2011-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <array>
#include <string>
#include <unordered_map>

#include "DNA_userdef_types.h"
#include "RNA_types.hh"

#include "BLI_set.hh"

#include "blender/id_map.h"
#include "blender/util.h"
#include "blender/viewport.h"

#include "scene/scene.h"
#include "session/session.h"

#include "util/map.h"
#include "util/set.h"

namespace blender {
struct DEGObjectIterData;
struct MeshSequenceCacheModifier;
}  // namespace blender

CCL_NAMESPACE_BEGIN

class Background;
class BlenderObjectCulling;
class BlenderViewportParameters;
class Camera;
class Film;
class Hair;
class Light;
class Mesh;
class Object;
class ParticleSystem;
class Scene;
class Shader;
class ShaderGraph;
class TaskPool;
struct UsdStageSync;
struct BlenderInstanceArrays;
class BlenderObjectCulling;

class BlenderSync {
 public:
  BlenderSync(blender::RenderEngine &b_engine,
              blender::Main &b_data,
              blender::Scene &b_scene,
              Scene *scene,
              bool preview,
              bool use_developer_ui,
              Progress &progress);
  ~BlenderSync();

  void reset(blender::Main &b_data, blender::Scene &b_scene);

  void tag_update();

  void set_bake_target(blender::Object &b_object);

  /* The session the USD proxies' stage is synced into (USD Nodes ADR 0087 › F2). */
  void set_session(Session *session)
  {
    session_ = session;
  }

  /* sync */
  void sync_recalc(blender::Depsgraph &b_depsgraph,
                   blender::bScreen *b_screen,
                   blender::View3D *b_v3d,
                   blender::RegionView3D *b_rv3d);
  void sync_data(blender::RenderData &b_render,
                 blender::Depsgraph &b_depsgraph,
                 blender::bScreen *b_screen,
                 blender::View3D *b_v3d,
                 blender::RegionView3D *b_rv3d,
                 const int width,
                 const int height,
                 const DeviceInfo &denoise_device_info);
  void sync_view_layer(blender::ViewLayer &b_view_layer);
  void sync_render_passes(blender::RenderLayer &b_rlay, blender::ViewLayer &b_view_layer);
  void sync_integrator(blender::ViewLayer &b_view_layer,
                       bool background,
                       const DeviceInfo &denoise_device_info);
  void sync_scene_attributes();
  void sync_camera(const blender::RenderData &b_render,
                   const int width,
                   const int height,
                   const char *viewname);
  void sync_view(const blender::Depsgraph *b_depsgraph,
                 blender::View3D *b_v3d,
                 blender::RegionView3D *b_rv3d,
                 const int width,
                 const int height);
  int get_layer_samples()
  {
    return view_layer.samples;
  }
  int get_layer_bound_samples()
  {
    return view_layer.bound_samples;
  }

  /* Early data free. */
  void free_data_after_sync(blender::Depsgraph &b_depsgraph);

  /* get parameters */
  static SceneParams get_scene_params(blender::UserDef &b_preferences,
                                      blender::Main &b_data,
                                      blender::Scene &b_scene,
                                      const bool background,
                                      const bool use_developer_ui);
  static SessionParams get_session_params(blender::RenderEngine &b_engine,
                                          blender::UserDef &b_preferences,
                                          blender::Scene &b_scene,
                                          bool background,
                                          float pixelsize);
  static BufferParams get_buffer_params(blender::View3D *b_v3d,
                                        blender::RegionView3D *b_rv3d,
                                        Camera *cam,
                                        const int width,
                                        const int height);

  static DenoiseParams get_denoise_params(blender::Scene &b_scene,
                                          blender::ViewLayer *b_view_layer,
                                          bool background,
                                          const DeviceInfo &denoise_device);

 private:
  /* sync */
  void sync_lights(blender::Depsgraph &b_depsgraph, bool update_all, bool update_time);
  void sync_materials(blender::Depsgraph &b_depsgraph, bool update_all, bool update_time);
  void sync_objects(blender::Depsgraph &b_depsgraph,
                    blender::bScreen *b_screen,
                    blender::View3D *b_v3d,
                    const float motion_time = 0.0f);
  void sync_objects_and_motion(blender::RenderData &b_render,
                               blender::Depsgraph &b_depsgraph,
                               blender::bScreen *b_screen,
                               blender::View3D *b_v3d,
                               blender::RegionView3D *b_rv3d,
                               const int width,
                               const int height);
  void sync_film(blender::ViewLayer &b_view_layer,
                 blender::bScreen *b_screen,
                 blender::View3D *b_v3d);
  void sync_view();

  /* Shader */
  array<Node *> find_used_shaders(blender::Object &b_ob);
  void sync_world(blender::Depsgraph &b_depsgraph,
                  blender::bScreen *b_screen,
                  blender::View3D *b_v3d,
                  bool update_all,
                  bool update_time);
  void sync_shaders(blender::Depsgraph &b_depsgraph,
                    blender::bScreen *b_screen,
                    blender::View3D *b_v3d,
                    bool update_all,
                    bool update_time);
  void sync_nodes(Shader *shader, blender::bNodeTree &b_ntree);

  bool scene_attr_needs_recalc(Shader *shader, blender::Depsgraph &b_depsgraph);
  void resolve_view_layer_attributes(Shader *shader,
                                     ShaderGraph *graph,
                                     blender::Depsgraph &b_depsgraph);

  /* Object */
  Object *sync_object(blender::ViewLayer &b_view_layer,
                      blender::Object &b_ob,
                      blender::DEGObjectIterData &b_deg_iter_data,
                      const float motion_time,
                      bool use_particle_hair,
                      bool show_lights,
                      BlenderObjectCulling &culling,
                      TaskPool *geom_task_pool);
  void sync_object_motion_init(blender::Object &b_parent, blender::Object &b_ob, Object *object);

  void sync_procedural(blender::Object &b_ob,
                       blender::MeshSequenceCacheModifier &b_mesh_cache,
                       bool has_subdivision);

  bool sync_object_attributes(blender::Object &b_ob,
                              blender::DEGObjectIterData &b_deg_iter_data,
                              Object *object);

  /* Volume */
  void sync_volume(BObjectInfo &b_ob_info, Volume *volume);

  /* Mesh */
  void sync_mesh(BObjectInfo &b_ob_info, Mesh *mesh);
  void sync_mesh_motion(BObjectInfo &b_ob_info, Mesh *mesh, int motion_step);

  /* Hair */
  void sync_hair(BObjectInfo &b_ob_info, Hair *hair);
  void sync_hair_motion(BObjectInfo &b_ob_info, Hair *hair, int motion_step);
  void sync_hair(Hair *hair, BObjectInfo &b_ob_info, bool motion, const int motion_step = 0);
  void sync_particle_hair(Hair *hair,
                          const blender::Mesh &b_mesh,
                          BObjectInfo &b_ob_info,
                          bool motion,
                          const int motion_step = 0);
  bool object_has_particle_hair(blender::Object *b_ob);

  /* Point Cloud */
  void sync_pointcloud(PointCloud *pointcloud, BObjectInfo &b_ob_info);
  void sync_pointcloud_motion(PointCloud *pointcloud,
                              BObjectInfo &b_ob_info,
                              const int motion_step = 0);

  /* Camera */
  void sync_camera_motion(const blender::RenderData &b_render,
                          blender::Object *b_ob,
                          const int width,
                          const int height,
                          const float motion_time);

  /* Geometry */
  Geometry *sync_geometry(BObjectInfo &b_ob_info,
                          bool object_updated,
                          bool use_particle_hair,
                          TaskPool *task_pool);

  void sync_geometry_motion(BObjectInfo &b_ob_info,
                            Object *object,
                            const float motion_time,
                            bool use_particle_hair,
                            TaskPool *task_pool);

  /* Light */
  Geometry *create_light(BObjectInfo &b_ob_info);
  void sync_light(BObjectInfo &b_ob_info, Light *light);
  void sync_background_light(blender::bScreen *b_screen, blender::View3D *b_v3d);

  /* Particles */
  bool sync_dupli_particle(blender::Object &b_parent,
                           blender::DEGObjectIterData &b_deg_iter_data,
                           blender::Object &b_ob,
                           Object *object);

  /* Images. */
  void sync_images();

  /* util */
  void find_shader(const blender::ID *id, array<Node *> &used_shaders, Shader *default_shader);
  bool BKE_object_is_modified(blender::Object &b_ob);
  bool object_is_geometry(BObjectInfo &b_ob_info);
  bool object_can_have_geometry(blender::Object &b_ob);
  bool object_is_light(blender::Object &b_ob);
  bool object_is_camera(blender::Object &b_ob);

  blender::Object *get_camera_object(blender::View3D *b_v3d, blender::RegionView3D *b_rv3d);
  blender::Object *get_dicing_camera_object(blender::View3D *b_v3d, blender::RegionView3D *b_rv3d);

  /* variables */
  blender::RenderEngine *b_engine;
  blender::Main *b_data;
  blender::Scene *b_scene;
  blender::Object *b_bake_target;

  enum ShaderFlags { SHADER_WITH_LAYER_ATTRS };

  id_map<const void *, Shader, ShaderFlags> shader_map;
  /* To keep track of the AOVs in consecutive view layers that are rendered, this is the old data
   * for comparing. */
  blender::Vector<std::pair<std::string, int>> shader_view_layer_aovs;
  id_map<ObjectKey, Object> object_map;
  id_map<void *, Procedural> procedural_map;
  id_map<GeometryKey, Geometry> geometry_map;
  id_map<ParticleSystemKey, ParticleSystem> particle_system_map;
  set<Geometry *> geometry_synced;
  set<Geometry *> geometry_motion_synced;
  set<Geometry *> geometry_motion_attribute_synced;
  /** Remember which geometries come from which objects to be able to sync them after changes. */
  map<void *, set<blender::ID *>> instance_geometries_by_object;
  set<float> motion_times;
  void *world_map;
  bool world_recalc;
  BlenderViewportParameters viewport_parameters;

  Scene *scene;
  Session *session_ = nullptr;
  /* USD proxies (usd_stage.cpp): the stage of the add-on's proxy layer in this scene, or null. */
  UsdStageSync *usd_stage_ = nullptr;
  /* USD proxies: lights whose sets the proxies' prim links extend, by name — Blender's own light and shadow sets the
   * pass started from, and what it wrote. Blender's sync writes a light's settings at every sync: with its own sets
   * unchanged it writes the pass's, or the light flipped between the two and the light tree was built anew at every
   * viewport sync (USD Nodes plan 37 > D10). */
  std::unordered_map<std::string, std::array<uint64_t, 4>> proxy_link_memberships_;
  /* Geometry Nodes instances as instance arrays (instance_arrays.cpp, USD Nodes plan 32): the arrays and prototypes
   * made this sync, and the owners whose copies the object loop skips. */
  BlenderInstanceArrays *instance_arrays_ = nullptr;
  set<uint32_t> instance_array_owners_; /* by session id */
  /* Objects updated since the last sync (sync_recalc), by session id: owners placing one of them are made again. */
  set<uint32_t> instance_arrays_updated_;
  void begin_instance_arrays_sync();
  void sync_instance_array_owners(blender::Depsgraph &b_depsgraph,
                                  blender::ViewLayer &b_view_layer,
                                  blender::View3D *b_v3d,
                                  float motion_time,
                                  BlenderObjectCulling &culling,
                                  blender::Set<const blender::Object *> &owners);
  void end_instance_arrays_sync();
  bool instance_arrays_enabled() const;
  static uint32_t instance_arrays_uid(const blender::Object &b_ob);
  bool sync_instance_arrays(blender::ViewLayer &b_view_layer,
                            blender::Object &b_ob,
                            BlenderObjectCulling &culling,
                            bool render);
  void sync_instance_arrays_motion(blender::Object &b_ob, float motion_time, bool render);
  void free_instance_arrays();
  /* What a copy of `b_ob` placed by `b_parent` renders with (sync_object and the instance arrays' prototypes). */
  PathRayVisibility object_visibility(blender::ViewLayer &b_view_layer,
                                      blender::Object &b_parent,
                                      blender::Object &b_ob,
                                      bool &use_holdout);
  void sync_object_settings(Object *object,
                            blender::Object &b_parent,
                            blender::Object &b_ob,
                            const BObjectInfo &b_ob_info,
                            bool use_holdout,
                            PathRayVisibility visibility);
  void sync_usd_stage(blender::Depsgraph &b_depsgraph,
                      const blender::Scene &b_scene,
                      float frame,
                      bool final_render);
  void free_usd_stage();
  bool preview;
  bool use_adaptive_subdivision = false;
  bool use_developer_ui;

  CurveShapeType curve_shape = CURVE_RIBBON;

  float dicing_rate;
  int max_subdivisions;

  struct RenderLayerInfo {
    string name;
    blender::Material *material_override = nullptr;
    blender::World *world_override = nullptr;
    bool use_background_shader = true;
    bool use_surfaces = true;
    bool use_hair = true;
    bool use_volumes = true;
    bool use_motion_blur = true;
    int samples = 0;
    bool bound_samples = false;
  } view_layer;

  Progress &progress;

  /* Indicates that `sync_recalc()` detected changes in the scene.
   * If this flag is false then the data is considered to be up-to-date and will not be
   * synchronized at all. */
  bool has_updates_ = true;

  float frame_last_synced = 0;
};

CCL_NAMESPACE_END
