/* SPDX-FileCopyrightText: 2011-2022 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include <pxr/imaging/hd/renderBuffer.h>

#include "GPU_batch.hh"
#include "GPU_shader.hh"
#include "GPU_texture.hh"

#include "engine.hh"
#include "vulkan_readback.hh"

namespace blender::render::hydra {

class DrawTexture {
 private:
  gpu::Texture *texture_ = nullptr;
  /* USDNODES: the depth AOV of renderers that render into buffers (plan 29 › B). */
  gpu::Texture *depth_texture_ = nullptr;
  gpu::Batch *batch_;

 public:
  DrawTexture();
  ~DrawTexture();

  /** USDNODES: `data` are the buffer's pixels when they were read already (#VulkanReadback). */
  void create_from_buffer(pxr::HdRenderBuffer *buffer, const void *data = nullptr);
  /** USDNODES: the depth buffer as a texture; null when the renderer gave no float depth. */
  gpu::Texture *create_depth_from_buffer(pxr::HdRenderBuffer *buffer, const void *data = nullptr);
  void draw(gpu::Shader *shader, const pxr::GfVec4d &viewport, gpu::Texture *tex = nullptr);
  /** USDNODES: colour and window depth together, so that overlays are hidden behind the image. */
  void draw_with_depth(const pxr::GfVec4d &viewport, gpu::Texture *color, gpu::Texture *depth);
  gpu::Texture *texture() const;

 private:
};

class ViewportEngine : public Engine {
 private:
  double time_begin_;
  DrawTexture draw_texture_;
  /* USDNODES: Storm's image on Vulkan (plan 29 › B). */
  VulkanReadback vulkan_readback_;

 public:
  using Engine::Engine;

  void render() override;
  void render(bContext *context);

 protected:
  const Object *camera_object() const override;
  void notify_status(float progress, const std::string &info, const std::string &status) override;

 private:
  void write_viewport_compositor_passes(int view_width, int view_height, const pxr::GfVec4i &border);
  /* USDNODES: Storm's images cleared before a frame (Vulkan; plan 37 > H13). False while they do not
   * exist yet. */
  bool clear_storm_aovs();
};

}  // namespace blender::render::hydra
