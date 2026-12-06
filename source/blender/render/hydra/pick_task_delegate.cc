/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/* USDNODES: see pick_task_delegate.hh. */

#include "pick_task_delegate.hh"

#ifdef WITH_OPENGL_BACKEND
#  include <epoxy/gl.h>
#endif

#include <iterator>

#include <pxr/imaging/hd/legacyTaskFactory.h>
#include <pxr/imaging/hd/legacyTaskSchema.h>
#include <pxr/imaging/hd/retainedDataSource.h>
#include <pxr/imaging/hd/rprimCollection.h>
#include <pxr/imaging/hd/tokens.h>

#include "GPU_context.hh"

namespace blender::render::hydra {

/* The pick image: the picked pixel and its neighbours, so that thin geometry is not missed. */
static const int PICK_SIZE = 5;

#ifdef WITH_OPENGL_BACKEND
/* On OpenGL Storm draws in Blender's own context, between Blender's draws. It needs a vertex array
 * (as the render task's delegate gives it: hgiGL and hdSt assume one in a core profile) and must
 * not meet the state Blender leaves set (no depth writes, a scissor), which keeps the pick image
 * empty. Storm changes state too (buffer and sampler bindings, the provoking vertex, sRGB
 * framebuffers, blending, the viewport). Blender caches what it set — a lost uniform buffer drew
 * the next frames with wrong colours — so everything is put back as it was. */
class OpenGLStateKeeper {
 private:
  static constexpr GLenum flags_[] = {
      GL_SCISSOR_TEST, GL_FRAMEBUFFER_SRGB, GL_BLEND, GL_DEPTH_TEST, GL_CULL_FACE, GL_STENCIL_TEST};
  GLboolean enabled_[std::size(flags_)];
  GLuint vao_ = 0;
  GLint draw_framebuffer_ = 0, read_framebuffer_ = 0, program_ = 0, depth_func_ = GL_LEQUAL;
  GLint viewport_[4], scissor_box_[4];
  GLboolean depth_mask_ = GL_TRUE, color_mask_[4];
  static constexpr int UNITS = 32, BINDINGS = 16;
  GLint samplers_[UNITS], uniform_buffers_[BINDINGS], storage_buffers_[BINDINGS];
  GLint active_texture_ = GL_TEXTURE0, array_buffer_ = 0, uniform_buffer_ = 0, storage_buffer_ = 0;
  GLint provoking_vertex_ = GL_LAST_VERTEX_CONVENTION;

 public:
  OpenGLStateKeeper()
  {
    for (size_t i = 0; i < std::size(flags_); i++) {
      enabled_[i] = glIsEnabled(flags_[i]);
    }
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw_framebuffer_);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_framebuffer_);
    glGetIntegerv(GL_CURRENT_PROGRAM, &program_);
    glGetIntegerv(GL_DEPTH_FUNC, &depth_func_);
    glGetIntegerv(GL_VIEWPORT, viewport_);
    glGetIntegerv(GL_SCISSOR_BOX, scissor_box_);
    glGetBooleanv(GL_DEPTH_WRITEMASK, &depth_mask_);
    glGetBooleanv(GL_COLOR_WRITEMASK, color_mask_);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active_texture_);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &array_buffer_);
    glGetIntegerv(GL_UNIFORM_BUFFER_BINDING, &uniform_buffer_);
    glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &storage_buffer_);
    glGetIntegerv(GL_PROVOKING_VERTEX, &provoking_vertex_);
    for (int unit = 0; unit < UNITS; unit++) {
      glActiveTexture(GL_TEXTURE0 + unit);
      glGetIntegerv(GL_SAMPLER_BINDING, &samplers_[unit]);
    }
    glActiveTexture(active_texture_);
    for (int binding = 0; binding < BINDINGS; binding++) {
      glGetIntegeri_v(GL_UNIFORM_BUFFER_BINDING, binding, &uniform_buffers_[binding]);
      glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, binding, &storage_buffers_[binding]);
    }
    glDepthMask(GL_TRUE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDisable(GL_SCISSOR_TEST);
    glGenVertexArrays(1, &vao_);
    glBindVertexArray(vao_);
  }

  ~OpenGLStateKeeper()
  {
    glBindVertexArray(0);
    glDeleteVertexArrays(1, &vao_);
    for (int unit = 0; unit < UNITS; unit++) {
      glBindSampler(unit, samplers_[unit]);
    }
    for (int binding = 0; binding < BINDINGS; binding++) {
      glBindBufferBase(GL_UNIFORM_BUFFER, binding, uniform_buffers_[binding]);
      glBindBufferBase(GL_SHADER_STORAGE_BUFFER, binding, storage_buffers_[binding]);
    }
    glBindBuffer(GL_UNIFORM_BUFFER, uniform_buffer_);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, storage_buffer_);
    glBindBuffer(GL_ARRAY_BUFFER, array_buffer_);
    glActiveTexture(active_texture_);
    glProvokingVertex(provoking_vertex_);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw_framebuffer_);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, read_framebuffer_);
    glUseProgram(program_);
    glDepthFunc(depth_func_);
    glViewport(viewport_[0], viewport_[1], viewport_[2], viewport_[3]);
    glScissor(scissor_box_[0], scissor_box_[1], scissor_box_[2], scissor_box_[3]);
    glDepthMask(depth_mask_);
    glColorMask(color_mask_[0], color_mask_[1], color_mask_[2], color_mask_[3]);
    for (size_t i = 0; i < std::size(flags_); i++) {
      if (enabled_[i]) {
        glEnable(flags_[i]);
      }
      else {
        glDisable(flags_[i]);
      }
    }
  }
};
#endif

PickTaskDelegate::PickTaskDelegate(pxr::HdRenderIndex *render_index,
                                   pxr::HdRetainedSceneIndexRefPtr task_scene_index,
                                   pxr::SdfPath const &task_id)
    : render_index_(render_index),
      task_scene_index_(std::move(task_scene_index)),
      task_id_(task_id)
{
  set_render_tags({pxr::HdRenderTagTokens->geometry});
}

void PickTaskDelegate::set_render_tags(const pxr::TfTokenVector &render_tags)
{
  /* USDNODES: the prims drawn are the prims picked (plan 29 > H). */
  pxr::HdContainerDataSourceHandle task_ds =
      pxr::HdLegacyTaskSchema::Builder()
          .SetFactory(
              pxr::HdRetainedTypedSampledDataSource<pxr::HdLegacyTaskFactorySharedPtr>::New(
                  pxr::HdMakeLegacyTaskFactory<pxr::HdxPickTask>()))
          .SetParameters(pxr::HdRetainedTypedSampledDataSource<pxr::HdxPickTaskParams>::New(
              pxr::HdxPickTaskParams()))
          .SetRenderTags(
              pxr::HdRetainedTypedSampledDataSource<pxr::TfTokenVector>::New(render_tags))
          .Build();
  /* USDNODES: the task anew, as the render task (#RenderTaskDelegate::set_render_tags): published again in place,
   * only its first change of tags was taken. */
  task_scene_index_->RemovePrims({task_id_});
  task_scene_index_->AddPrims({{task_id_,
                                pxr::HdPrimTypeTokens->task,
                                pxr::HdRetainedContainerDataSource::New(
                                    pxr::HdLegacyTaskSchema::GetSchemaToken(), task_ds)}});
}

bool PickTaskDelegate::pick(pxr::HdEngine *engine,
                            const pxr::GfMatrix4d &view,
                            const pxr::GfMatrix4d &projection,
                            pxr::HdxPickHit &r_hit)
{
  pxr::HdxPickHitVector hits;
  pxr::HdxPickTaskContextParams params;
  params.resolution = pxr::GfVec2i(PICK_SIZE, PICK_SIZE);
  params.resolveMode = pxr::HdxPickTokens->resolveNearestToCenter;
  params.viewMatrix = view;
  params.projectionMatrix = projection;
  params.collection = pxr::HdRprimCollection(pxr::HdTokens->geometry,
                                             pxr::HdReprSelector(pxr::HdReprTokens->smoothHull));
  params.outHits = &hits;
  engine->SetTaskContextData(pxr::HdxPickTokens->pickParams, pxr::VtValue(params));

  pxr::HdTaskSharedPtrVector tasks = {render_index_->GetTask(task_id_)};
#ifdef WITH_OPENGL_BACKEND
  if (GPU_backend_get_type() == GPU_BACKEND_OPENGL) {
    const OpenGLStateKeeper keeper;
    engine->Execute(render_index_, &tasks);
  }
  else
#endif
  {
    engine->Execute(render_index_, &tasks);
  }

  if (hits.empty() || !hits.front().IsValid()) {
    return false;
  }
  r_hit = hits.front();
  return true;
}

}  // namespace blender::render::hydra
