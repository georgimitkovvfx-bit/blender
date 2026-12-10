/* SPDX-FileCopyrightText: 2011-2022 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "viewport_engine.hh"
#include "camera.hh"

#include <pxr/base/gf/camera.h>
#include <pxr/imaging/glf/drawTarget.h>
#include <pxr/imaging/hd/aov.h>
#include <pxr/imaging/hgi/graphicsCmds.h>
#include <pxr/imaging/hgi/graphicsCmdsDesc.h>
#include <pxr/imaging/hgi/hgi.h>
#include <pxr/imaging/hgi/texture.h>
#include <pxr/usd/usdGeom/camera.h>

#include "DNA_camera_types.h"
#include "DNA_scene_types.h"
#include "DNA_screen_types.h"
#include "DNA_vec_types.h" /* This include must be before `BKE_camera.h` due to `rctf` type. */
#include "DNA_view3d_types.h"

#include "BLI_math_matrix_c.hh"
#include "BLI_time.hh"
#include "BLI_timecode.hh"

#include "BKE_camera.h"
#include "BKE_compositor.hh"
#include "BKE_context.hh"

#include "GPU_context.hh"
#include "GPU_matrix.hh"
#include "GPU_shader.hh"
#include "GPU_texture.hh"

#include "DRW_gpu_wrapper.hh"
#include "DRW_render.hh"

#include "DEG_depsgraph_query.hh"

#include "RE_engine.h"

#include "gpu_shader_create_info.hh"

namespace blender::render::hydra {

struct ViewSettings {
  int screen_width;
  int screen_height;
  pxr::GfVec4i border;
  pxr::GfCamera camera;

  ViewSettings(bContext *context);

  int width();
  int height();
};

ViewSettings::ViewSettings(bContext *context)
{
  View3D *view3d = CTX_wm_view3d(context);
  RegionView3D *region_data = static_cast<RegionView3D *>(CTX_wm_region_data(context));
  ARegion *region = CTX_wm_region(context);
  Depsgraph *depsgraph = CTX_data_ensure_evaluated_depsgraph(context);
  Scene *scene = DEG_get_evaluated_scene(depsgraph);

  screen_width = region->winx;
  screen_height = region->winy;

  /* Apply the render border. */
  int x1 = 0, y1 = 0;
  int x2 = screen_width, y2 = screen_height;

  rctf border_rect;
  if (BKE_camera_view_render_border(scene,
                                    depsgraph,
                                    view3d,
                                    region_data,
                                    screen_width,
                                    screen_height,
                                    &border_rect,
                                    nullptr))
  {
    x1 = std::max(std::min(int(border_rect.xmin), screen_width), 0);
    x2 = std::max(std::min(int(border_rect.xmax), screen_width), 0);
    y1 = std::max(std::min(int(border_rect.ymin), screen_height), 0);
    y2 = std::max(std::min(int(border_rect.ymax), screen_height), 0);
  }

  border = pxr::GfVec4i(x1, y1, x2, y2);

  camera = gf_camera(depsgraph,
                     view3d,
                     region,
                     pxr::GfVec4f(float(border[0]) / screen_width,
                                  float(border[1]) / screen_height,
                                  float(width()) / screen_width,
                                  float(height()) / screen_height));
}

int ViewSettings::width()
{
  return border[2] - border[0];
}

int ViewSettings::height()
{
  return border[3] - border[1];
}

DrawTexture::DrawTexture()
{
  float coords[8] = {0.0, 0.0, 1.0, 0.0, 1.0, 1.0, 0.0, 1.0};

  GPUVertFormat format = {0};
  GPU_vertformat_attr_add(&format, "pos", gpu::VertAttrType::SFLOAT_32_32);
  GPU_vertformat_attr_add(&format, "texCoord", gpu::VertAttrType::SFLOAT_32_32);
  gpu::VertBuf *vbo = GPU_vertbuf_create_with_format(format);
  GPU_vertbuf_data_alloc(*vbo, 4);
  GPU_vertbuf_attr_fill(vbo, 0, coords);
  GPU_vertbuf_attr_fill(vbo, 1, coords);

  batch_ = GPU_batch_create_ex(GPU_PRIM_TRI_FAN, vbo, nullptr, GPU_BATCH_OWNS_VBO);
}

DrawTexture::~DrawTexture()
{
  if (texture_) {
    GPU_texture_free(texture_);
  }
  if (depth_texture_) {
    GPU_texture_free(depth_texture_);
  }
  GPU_batch_discard(batch_);
}

/* USDNODES: the image with its depth (plan 29 › B). Made from source text like a Python shader, so
 * that no file outside this folder is touched. Null when it does not compile: colour only then. */
static gpu::Shader *composite_shader()
{
  static gpu::Shader *shader = nullptr;
  static bool tried = false;
  if (!tried) {
    tried = true;
    using namespace gpu::shader;
    static StageInterfaceInfo interface("hydra_viewport_composite_iface", "");
    interface.smooth(Type::float2_t, "uv");
    /* The name the run-time path declares the resources of. */
    ShaderCreateInfo info("pyGPU_Shader");
    info.vertex_in(0, Type::float2_t, "pos");
    info.vertex_in(1, Type::float2_t, "texCoord");
    info.vertex_out(interface);
    info.push_constant(Type::float4x4_t, "ModelViewProjectionMatrix");
    info.sampler(0, ImageType::Float2D, "image");
    info.sampler(1, ImageType::Float2D, "depth_image");
    info.fragment_out(0, Type::float4_t, "fragColor");
    info.depth_write(DepthWrite::ANY);
    info.vertex_source("gpu_shader_python_base.glsl");
    info.vertex_source_generated =
        "void main() { uv = texCoord; gl_Position = ModelViewProjectionMatrix * vec4(pos, 0.0, "
        "1.0); }";
    info.fragment_source("gpu_shader_python_base.glsl");
    info.fragment_source_generated =
        "void main() { fragColor = texture(image, uv); gl_FragDepth = texture(depth_image, uv).r; "
        "}";
    shader = GPU_shader_create_from_info_python(
        reinterpret_cast<const GPUShaderCreateInfo *>(&info));
  }
  return shader;
}

gpu::Texture *DrawTexture::create_depth_from_buffer(pxr::HdRenderBuffer *buffer,
                                                    const void *data)
{
  if (buffer == nullptr || buffer->GetFormat() != pxr::HdFormat::HdFormatFloat32) {
    return nullptr;
  }
  if (depth_texture_ && (GPU_texture_width(depth_texture_) != buffer->GetWidth() ||
                         GPU_texture_height(depth_texture_) != buffer->GetHeight()))
  {
    GPU_texture_free(depth_texture_);
    depth_texture_ = nullptr;
  }
  if (depth_texture_ == nullptr) {
    depth_texture_ = GPU_texture_create_2d("tex_hydra_render_viewport_depth",
                                           buffer->GetWidth(),
                                           buffer->GetHeight(),
                                           1,
                                           gpu::TextureFormat::SFLOAT_32,
                                           GPU_TEXTURE_USAGE_GENERAL,
                                           nullptr);
  }
  if (data) {
    GPU_texture_update(depth_texture_, GPU_DATA_FLOAT, data);
  }
  else {
    GPU_texture_update(depth_texture_, GPU_DATA_FLOAT, buffer->Map());
    buffer->Unmap();
  }
  return depth_texture_;
}

void DrawTexture::draw_with_depth(const pxr::GfVec4d &viewport,
                                  gpu::Texture *color,
                                  gpu::Texture *depth)
{
  gpu::Shader *shader = composite_shader();
  GPU_shader_bind(shader);
  const int depth_slot = GPU_shader_get_sampler_binding(shader, "depth_image");
  GPU_texture_bind(depth, depth_slot);
  GPU_shader_uniform_1i(shader, "depth_image", depth_slot);
  draw(shader, viewport, color);
  GPU_texture_unbind(depth);
}

void DrawTexture::create_from_buffer(pxr::HdRenderBuffer *buffer, const void *data)
{
  if (buffer == nullptr) {
    return;
  }

  gpu::TextureFormat texture_format;
  eGPUDataFormat data_format;

  if (buffer->GetFormat() == pxr::HdFormat::HdFormatFloat16Vec4) {
    texture_format = gpu::TextureFormat::SFLOAT_16_16_16_16;
    data_format = GPU_DATA_HALF_FLOAT;
  }
  else {
    texture_format = gpu::TextureFormat::SFLOAT_32_32_32_32;
    data_format = GPU_DATA_FLOAT;
  }

  if (texture_ && (GPU_texture_width(texture_) != buffer->GetWidth() ||
                   GPU_texture_height(texture_) != buffer->GetHeight() ||
                   GPU_texture_format(texture_) != texture_format))
  {
    GPU_texture_free(texture_);
    texture_ = nullptr;
  }

  if (texture_ == nullptr) {
    texture_ = GPU_texture_create_2d("tex_hydra_render_viewport",
                                     buffer->GetWidth(),
                                     buffer->GetHeight(),
                                     1,
                                     texture_format,
                                     GPU_TEXTURE_USAGE_GENERAL,
                                     nullptr);
  }

  if (data) {
    GPU_texture_update(texture_, data_format, data);
  }
  else {
    GPU_texture_update(texture_, data_format, buffer->Map());
    buffer->Unmap();
  }
}

void DrawTexture::draw(gpu::Shader *shader, const pxr::GfVec4d &viewport, gpu::Texture *tex)
{
  if (!tex) {
    tex = texture_;
  }
  int slot = GPU_shader_get_sampler_binding(shader, "image");
  GPU_texture_bind(tex, slot);
  GPU_shader_uniform_1i(shader, "image", slot);

  GPU_matrix_push();
  GPU_matrix_translate_2f(viewport[0], viewport[1]);
  GPU_matrix_scale_2f(viewport[2] - viewport[0], viewport[3] - viewport[1]);
  GPU_batch_set_shader(batch_, shader);
  GPU_batch_draw(batch_);
  GPU_matrix_pop();
}

gpu::Texture *DrawTexture::texture() const
{
  return texture_;
}

bool ViewportEngine::clear_storm_aovs()
{
  /* USDNODES: Storm on Vulkan never clears the images it renders into: Blender clears its own
   * framebuffer only on OpenGL (#GPURenderTaskDelegate). A new image's depth is 0 there, every
   * surface fails the depth test and the viewport stays empty; later every frame drew over the last
   * (moving, the stage left a trail). Each image is cleared here, the multisampled one Storm draws
   * into and the one it resolves to. */
  bool any = false;
  for (const pxr::TfToken &aov : {pxr::HdAovTokens->color, pxr::HdAovTokens->depth}) {
    pxr::HdRenderBuffer *buffer = render_task_delegate_->get_aov_buffer(aov);
    if (buffer == nullptr) {
      continue;
    }
    for (const bool multi_sampled : {true, false}) {
      if (multi_sampled && !buffer->IsMultiSampled()) {
        continue;
      }
      const pxr::VtValue resource = buffer->GetResource(multi_sampled);
      if (!resource.IsHolding<pxr::HgiTextureHandle>()) {
        continue;
      }
      const pxr::HgiTextureHandle texture = resource.UncheckedGet<pxr::HgiTextureHandle>();
      if (!texture) {
        continue;
      }
      const pxr::HgiTextureDesc &texture_desc = texture->GetDescriptor();
      const bool is_depth = texture_desc.usage & pxr::HgiTextureUsageBitsDepthTarget;
      pxr::HgiAttachmentDesc attachment;
      attachment.format = texture_desc.format;
      attachment.usage = texture_desc.usage;
      attachment.loadOp = pxr::HgiAttachmentLoadOpClear;
      attachment.storeOp = pxr::HgiAttachmentStoreOpStore;
      attachment.clearValue = is_depth ? pxr::GfVec4f(1.0f, 0.0f, 0.0f, 0.0f) :
                                         pxr::GfVec4f(0.0f);
      pxr::HgiGraphicsCmdsDesc desc;
      if (is_depth) {
        desc.depthAttachmentDesc = attachment;
        desc.depthTexture = texture;
      }
      else {
        desc.colorAttachmentDescs.push_back(attachment);
        desc.colorTextures.push_back(texture);
      }
      pxr::HgiGraphicsCmdsUniquePtr commands = hgi_->CreateGraphicsCmds(desc);
      hgi_->SubmitCmds(commands.get());
      any = true;
    }
  }
  return any;
}

void ViewportEngine::render()
{
  /* USDNODES: a viewport whose update failed (an error in the engine's Python view_update) was never synced: nothing
   * to draw (Engine::tasks read the scene it never got; the user's crash, USD Nodes plan 33 > G). */
  if (scene_ == nullptr || depsgraph_ == nullptr) {
    return;
  }
  ViewSettings view_settings(context_);
  if (view_settings.width() * view_settings.height() == 0) {
    return;
  };
  drawn_size_ = pxr::GfVec2i(view_settings.screen_width, view_settings.screen_height);
  drawn_border_ = view_settings.border;

  free_camera_delegate_->SetCamera(view_settings.camera);

  pxr::GfVec4d viewport(0.0, 0.0, view_settings.width(), view_settings.height());
  render_task_delegate_->set_viewport(viewport);
  if (light_tasks_delegate_) {
    light_tasks_delegate_->set_viewport(viewport);
  }

  /* USDNODES: the AOVs this draw needs, and no others (USD Nodes plan 37 > E6). */
  pxr::TfTokenVector aovs = {pxr::HdAovTokens->color, pxr::HdAovTokens->depth};
  if (pick_ids_ && BLI_time_now_seconds() - pick_ids_time_ > PICK_IDS_IDLE_SECONDS) {
    pick_ids_ = false; /* the next pick asks for them again, as the first did */
  }
  if (!pick_task_delegate_ && pick_ids_ && !stages_.empty()) {
    /* USDNODES: render delegates without Storm's pick task are picked from their id AOVs, once a
     * pick has asked for them (#Engine::pick_ids_enable). */
    aovs.push_back(pxr::HdAovTokens->primId);
    aovs.push_back(pxr::HdAovTokens->instanceId);
  }
  /* USDNODES: the AOVs the viewport compositor reads (USD Nodes plan 33 > E2) — while it runs, and from a
   * renderer's buffers: Storm on OpenGL draws into two textures, color and depth, and has no others (it logged
   * "Invalid AOV" at every frame, plan 37 > E5). */
  const View3D *v3d = CTX_wm_view3d(context_);
  const RegionView3D *rv3d = CTX_wm_region_view3d(context_);
  const bool compositing = v3d && rv3d && !viewport_aovs_.is_empty() &&
                           !dynamic_cast<GPURenderTaskDelegate *>(render_task_delegate_.get()) &&
                           bke::compositor::is_viewport_compositor_enabled(*v3d, *rv3d);
  if (compositing) {
    for (const auto &[pass_name, aov] : viewport_aovs_) {
      aovs.push_back(aov);
    }
  }
  render_task_delegate_->keep_aovs(aovs);
  for (const pxr::TfToken &aov : aovs) {
    render_task_delegate_->add_aov(aov);
  }

  /* USDNODES: an add-on's edits of a kept stage come without a depsgraph update (no sync). */
  stages_apply_pending_updates();

  gpu::FrameBuffer *view_framebuffer = GPU_framebuffer_active_get();
  render_task_delegate_->bind();

  auto t = tasks();
  if (hgi_ && GPU_backend_get_type() == GPU_BACKEND_VULKAN &&
      render_delegate_name_ == "HdStormRendererPlugin" && !clear_storm_aovs())
  {
    /* The first frame makes the images: once more, cleared. */
    engine_->Execute(render_index_.get(), &t);
    clear_storm_aovs();
    t = tasks();
  }
  engine_->Execute(render_index_.get(), &t);

  render_task_delegate_->unbind();

  GPU_framebuffer_bind(view_framebuffer);

  pxr::GfVec4d draw_viewport(view_settings.border[0],
                             view_settings.border[1],
                             view_settings.border[2],
                             view_settings.border[3]);
  GPURenderTaskDelegate *gpu_task = dynamic_cast<GPURenderTaskDelegate *>(
      render_task_delegate_.get());
  gpu::Texture *color = nullptr;
  gpu::Texture *depth = nullptr;
  /* USDNODES: an engine with `bl_write_viewport_depth` gets the renderer's depth too (the draw
   * manager has depth writing on for it): overlays are hidden behind the image's geometry. */
  const bool write_depth = (bl_engine_->type->flag & RE_WRITE_VIEWPORT_DEPTH) &&
                           composite_shader() != nullptr;
  if (gpu_task) {
    color = gpu_task->get_aov_texture(pxr::HdAovTokens->color);
    depth = write_depth ? gpu_task->get_aov_texture(pxr::HdAovTokens->depth) : nullptr;
  }
  else {
    pxr::HdRenderBuffer *color_buffer = render_task_delegate_->get_aov_buffer(
        pxr::HdAovTokens->color);
    pxr::HdRenderBuffer *depth_buffer = write_depth ? render_task_delegate_->get_aov_buffer(
                                                          pxr::HdAovTokens->depth) :
                                                      nullptr;
    /* USDNODES: Storm on Vulkan: both images in one fast read; any other renderer maps its
     * buffers. */
    const void *color_data = nullptr;
    const void *depth_data = nullptr;
    if (hgi_) {
      vulkan_readback_.read(color_buffer, depth_buffer, &color_data, &depth_data);
    }
    draw_texture_.create_from_buffer(color_buffer, color_data);
    color = draw_texture_.texture();
    depth = depth_buffer ? draw_texture_.create_depth_from_buffer(depth_buffer, depth_data) :
                           nullptr;
  }
  if (depth) {
    draw_texture_.draw_with_depth(draw_viewport, color, depth);
  }
  else {
    gpu::Shader *shader = GPU_shader_get_builtin_shader(GPU_SHADER_3D_IMAGE);
    GPU_shader_bind(shader);
    draw_texture_.draw(shader, draw_viewport, color);
  }

  GPU_shader_unbind();

  if (compositing) {
    write_viewport_compositor_passes(view_settings.screen_width, view_settings.screen_height, view_settings.border);
  }

  if (renderer_percent_done() == 0.0f) {
    time_begin_ = BLI_time_now_seconds();
  }

  char elapsed_time[32];

  BLI_timecode_string_from_time_simple(
      elapsed_time, sizeof(elapsed_time), BLI_time_now_seconds() - time_begin_);

  float percent_done = renderer_percent_done();
  if (!render_task_delegate_->is_converged()) {
    notify_status(percent_done / 100.0,
                  std ::string("Time: ") + elapsed_time +
                      " | Done: " + std::to_string(int(percent_done)) + "%",
                  "Render");
    bl_engine_->flag |= RE_ENGINE_DO_DRAW;
  }
  else {
    notify_status(percent_done / 100.0, std::string("Time: ") + elapsed_time, "Rendering Done");
  }
}

/* USDNODES: each AOV the viewport compositor reads into its pass texture (USD Nodes plan 33 > E2), as
 * EEVEE fills them: a renderer's buffers uploaded as floats (RGB as RGBA), at the size of the view — a render
 * border's image placed where it is drawn, the rest empty (plan 37 > E5: the passes were the border's size). */
void ViewportEngine::write_viewport_compositor_passes(const int view_width,
                                                      const int view_height,
                                                      const pxr::GfVec4i &border)
{
  for (const auto &[pass_name, aov] : viewport_aovs_) {
    pxr::HdRenderBuffer *buffer = render_task_delegate_->get_aov_buffer(aov);
    if (buffer == nullptr || buffer->GetWidth() == 0 || buffer->GetHeight() == 0) {
      continue;
    }
    const int width = int(buffer->GetWidth());
    const int height = int(buffer->GetHeight());
    const int channels = int(pxr::HdGetComponentCount(buffer->GetFormat()));
    Vector<float> data(int64_t(width) * height * channels);
    render_task_delegate_->read_aov(aov, data.data());
    const int out_channels = channels >= 3 ? 4 : channels;
    const gpu::TextureFormat format = out_channels == 4 ? gpu::TextureFormat::SFLOAT_32_32_32_32 :
                                      out_channels == 2 ? gpu::TextureFormat::SFLOAT_32_32 :
                                                          gpu::TextureFormat::SFLOAT_32;
    /* The buffer may be smaller than the border (a resolution scale): its pixels spread over it. */
    const int x0 = border[0], y0 = border[1];
    const int border_width = std::max(1, border[2] - border[0]);
    const int border_height = std::max(1, border[3] - border[1]);
    Vector<float> pixels(int64_t(view_width) * view_height * out_channels, 0.0f);
    for (int row = 0; row < border_height && y0 + row < view_height; row++) {
      const int source_row = std::min(height - 1, row * height / border_height);
      for (int column = 0; column < border_width && x0 + column < view_width; column++) {
        const int source_column = std::min(width - 1, column * width / border_width);
        const float *in = &data[(int64_t(source_row) * width + source_column) * channels];
        float *out = &pixels[(int64_t(y0 + row) * view_width + x0 + column) * out_channels];
        for (int c = 0; c < std::min(channels, out_channels); c++) {
          out[c] = in[c];
        }
        if (channels == 3) {
          out[3] = 1.0f;
        }
      }
    }
    draw::TextureFromPool &pass = DRW_viewport_pass_texture_get(pass_name.c_str());
    pass.acquire_2d(int2(view_width, view_height), format);
    GPU_texture_update(pass, GPU_DATA_FLOAT, pixels.data());
  }
}

void ViewportEngine::render(bContext *context)
{
  context_ = context;
  render();
}

const Object *ViewportEngine::camera_object() const
{
  const View3D *v3d = context_ ? CTX_wm_view3d(context_) : nullptr;
  if (v3d && v3d->camera) {
    return DEG_get_evaluated(depsgraph_, v3d->camera);
  }
  return scene_->camera;
}

void ViewportEngine::notify_status(float /*progress*/,
                                   const std::string &info,
                                   const std::string &status)
{
  RE_engine_update_stats(bl_engine_, status.c_str(), info.c_str());
}

}  // namespace blender::render::hydra
