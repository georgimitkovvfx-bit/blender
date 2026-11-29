/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/* USDNODES: see vulkan_readback.hh. */

#include "vulkan_readback.hh"

#ifdef WITH_VULKAN_BACKEND

/* Before USD's headers: Blender does not link Vulkan's functions, it loads them (volk), and the
 * Vulkan headers must come without prototypes. */
#  define VOLK_NAMESPACE
#  include "volk.h"

#  include <pxr/imaging/hgi/texture.h>
#  include <pxr/imaging/hgiVulkan/commandBuffer.h>
#  include <pxr/imaging/hgiVulkan/commandQueue.h>
#  include <pxr/imaging/hgiVulkan/device.h>
#  include <pxr/imaging/hgiVulkan/texture.h>

namespace blender::render::hydra {

struct VulkanReadback::Staging {
  /* The functions of Storm's device (not Blender's: that is another one). */
  volk::VolkDeviceTable vk = {};
  VkDevice device = VK_NULL_HANDLE;
  VkBuffer buffer = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  void *mapped = nullptr;
  VkDeviceSize size = 0;

  void free()
  {
    if (device == VK_NULL_HANDLE) {
      return;
    }
    if (mapped) {
      vk.vkUnmapMemory(device, memory);
    }
    if (buffer != VK_NULL_HANDLE) {
      vk.vkDestroyBuffer(device, buffer, nullptr);
    }
    if (memory != VK_NULL_HANDLE) {
      vk.vkFreeMemory(device, memory, nullptr);
    }
    *this = Staging();
  }

  /* A buffer of at least `wanted` bytes in memory the CPU reads fast (host cached). */
  bool ensure(pxr::HgiVulkanDevice *hgi_device, const VkDeviceSize wanted)
  {
    if (device == hgi_device->GetVulkanDevice() && size >= wanted) {
      return true;
    }
    free();
    device = hgi_device->GetVulkanDevice();
    volk::volkLoadDeviceTable(&vk, device);

    VkBufferCreateInfo buffer_info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buffer_info.size = wanted;
    buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vk.vkCreateBuffer(device, &buffer_info, nullptr, &buffer) != VK_SUCCESS) {
      free();
      return false;
    }
    VkMemoryRequirements requirements;
    vk.vkGetBufferMemoryRequirements(device, buffer, &requirements);
    VkPhysicalDeviceMemoryProperties properties;
    volk::vkGetPhysicalDeviceMemoryProperties(hgi_device->GetVulkanPhysicalDevice(), &properties);
    const VkMemoryPropertyFlags flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                        VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < properties.memoryTypeCount; i++) {
      if ((requirements.memoryTypeBits & (1u << i)) &&
          (properties.memoryTypes[i].propertyFlags & flags) == flags)
      {
        type = i;
        break;
      }
    }
    VkMemoryAllocateInfo allocate_info = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocate_info.allocationSize = requirements.size;
    allocate_info.memoryTypeIndex = type;
    if (type == UINT32_MAX ||
        vk.vkAllocateMemory(device, &allocate_info, nullptr, &memory) != VK_SUCCESS ||
        vk.vkBindBufferMemory(device, buffer, memory, 0) != VK_SUCCESS ||
        vk.vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS)
    {
      free();
      return false;
    }
    size = wanted;
    return true;
  }
};

VulkanReadback::~VulkanReadback()
{
  if (staging_) {
    staging_->free();
    delete staging_;
  }
}

/* Storm's texture of a render buffer, when it is a Vulkan one. */
static pxr::HgiVulkanTexture *vulkan_texture(pxr::HdRenderBuffer *buffer)
{
  if (buffer == nullptr) {
    return nullptr;
  }
  buffer->Resolve();
  const pxr::VtValue resource = buffer->GetResource(false);
  if (!resource.IsHolding<pxr::HgiTextureHandle>()) {
    return nullptr;
  }
  return dynamic_cast<pxr::HgiVulkanTexture *>(resource.UncheckedGet<pxr::HgiTextureHandle>().Get());
}

static VkDeviceSize byte_size(const pxr::HgiVulkanTexture *texture)
{
  const pxr::HgiTextureDesc &desc = texture->GetDescriptor();
  /* Of a depth and stencil image only the depth is copied: 32 bit floats. */
  const size_t texel = (desc.usage & pxr::HgiTextureUsageBitsDepthTarget) ?
                           sizeof(float) :
                           pxr::HgiGetDataSizeOfFormat(desc.format);
  return VkDeviceSize(desc.dimensions[0]) * VkDeviceSize(desc.dimensions[1]) * texel;
}

static void copy_to_buffer(const volk::VolkDeviceTable &vk,
                           pxr::HgiVulkanCommandBuffer *commands,
                           pxr::HgiVulkanTexture *texture,
                           const VkBuffer buffer,
                           const VkDeviceSize offset)
{
  const pxr::HgiTextureDesc &desc = texture->GetDescriptor();
  const bool is_depth = desc.usage & pxr::HgiTextureUsageBitsDepthTarget;
  const VkImageLayout layout = texture->GetImageLayout();
  const VkAccessFlags access = pxr::HgiVulkanTexture::GetDefaultAccessFlags(desc.usage);
  texture->LayoutBarrier(commands,
                         layout,
                         VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         access,
                         VK_ACCESS_TRANSFER_READ_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT);
  VkBufferImageCopy region = {};
  region.bufferOffset = offset;
  region.imageSubresource.aspectMask = is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT :
                                                  VK_IMAGE_ASPECT_COLOR_BIT;
  region.imageSubresource.layerCount = 1;
  region.imageExtent = {uint32_t(desc.dimensions[0]), uint32_t(desc.dimensions[1]), 1};
  vk.vkCmdCopyImageToBuffer(commands->GetVulkanCommandBuffer(),
                         texture->GetImage(),
                         VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         buffer,
                         1,
                         &region);
  /* Back to the layout Storm left it in and expects to find. */
  texture->LayoutBarrier(commands,
                         VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         layout,
                         VK_ACCESS_TRANSFER_READ_BIT,
                         access,
                         VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
}

bool VulkanReadback::read(pxr::HdRenderBuffer *color,
                          pxr::HdRenderBuffer *depth,
                          const void **r_color,
                          const void **r_depth)
{
  pxr::HgiVulkanTexture *color_texture = vulkan_texture(color);
  pxr::HgiVulkanTexture *depth_texture = vulkan_texture(depth);
  if (color_texture == nullptr) {
    return false;
  }
  /* A multiple of 16: every texel format's size divides it, as the copies' offsets must. */
  const VkDeviceSize depth_offset = (byte_size(color_texture) + 15) & ~VkDeviceSize(15);
  const VkDeviceSize size = depth_offset + (depth_texture ? byte_size(depth_texture) : 0);
  pxr::HgiVulkanDevice *device = color_texture->GetDevice();
  if (staging_ == nullptr) {
    staging_ = new Staging();
  }
  if (!staging_->ensure(device, size)) {
    return false;
  }

  /* One command buffer after Storm's own on the same queue: the image is rendered when it runs. */
  pxr::HgiVulkanCommandQueue *queue = device->GetCommandQueue();
  pxr::HgiVulkanCommandBuffer *commands = queue->AcquireCommandBuffer();
  copy_to_buffer(staging_->vk, commands, color_texture, staging_->buffer, 0);
  if (depth_texture) {
    copy_to_buffer(staging_->vk, commands, depth_texture, staging_->buffer, depth_offset);
  }
  queue->SubmitToQueue(commands, pxr::HgiSubmitWaitTypeWaitUntilCompleted);

  *r_color = staging_->mapped;
  *r_depth = depth_texture ? static_cast<const char *>(staging_->mapped) + depth_offset : nullptr;
  return true;
}

}  // namespace blender::render::hydra

#else

namespace blender::render::hydra {

struct VulkanReadback::Staging {};

VulkanReadback::~VulkanReadback() = default;

bool VulkanReadback::read(pxr::HdRenderBuffer * /*color*/,
                          pxr::HdRenderBuffer * /*depth*/,
                          const void ** /*r_color*/,
                          const void ** /*r_depth*/)
{
  return false;
}

}  // namespace blender::render::hydra

#endif
