/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/* USDNODES: Storm's image read back fast on Vulkan (USD Nodes plan 29 › B, ADR 0085).
 *
 * On Vulkan Storm renders on a device of its own, so its colour and depth reach Blender's viewport
 * through the CPU. `HdRenderBuffer::Map` does that through a staging buffer whose memory is not
 * cached on the CPU side: reading it costs about 4.6 ms a megabyte (80 ms a frame for a 1.4 Mpx
 * view, 12 frames a second). Here both images are copied by one command buffer into one buffer
 * of CPU-cached memory, which is kept for the next frame. */

#include <cstddef>

#include <pxr/imaging/hd/renderBuffer.h>

namespace blender::render::hydra {

class VulkanReadback {
 private:
  struct Staging;
  Staging *staging_ = nullptr;

 public:
  VulkanReadback() = default;
  VulkanReadback(const VulkanReadback &) = delete;
  VulkanReadback &operator=(const VulkanReadback &) = delete;
  ~VulkanReadback();

  /**
   * The pixels of two of Storm's render buffers, the second one optional. False when this is not
   * Storm on Vulkan (or it failed): `HdRenderBuffer::Map` then. The pointers stay valid until the
   * next call.
   */
  bool read(pxr::HdRenderBuffer *color,
            pxr::HdRenderBuffer *depth,
            const void **r_color,
            const void **r_depth);
};

}  // namespace blender::render::hydra
