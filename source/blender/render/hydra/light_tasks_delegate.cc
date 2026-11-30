/* SPDX-FileCopyrightText: 2011-2022 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "light_tasks_delegate.hh"

#include <pxr/imaging/glf/simpleLight.h>
#include <pxr/imaging/hd/light.h>
#include <pxr/imaging/hd/lightSchema.h>
#include <pxr/imaging/hd/retainedDataSource.h>
#include <pxr/imaging/hd/tokens.h>
#include <pxr/imaging/hd/xformSchema.h>
#include "engine.hh"

#include <pxr/imaging/hd/legacyTaskFactory.h>
#include <pxr/imaging/hd/legacyTaskSchema.h>
#include <pxr/imaging/hd/retainedDataSource.h>
#include <pxr/imaging/hd/sceneIndexObserver.h>
#include <pxr/imaging/hd/tokens.h>

namespace blender::render::hydra {

LightTasksDelegate::LightTasksDelegate(pxr::HdRenderIndex *render_index,
                                       pxr::HdRetainedSceneIndexRefPtr task_scene_index,
                                       pxr::SdfPath const &base_id)
    : render_index_(render_index),
      task_scene_index_(std::move(task_scene_index)),
      simple_task_id_(base_id.AppendElementString("simpleTask")),
      skydome_task_id_(base_id.AppendElementString("skydomeTask")),
      headlight_id_(base_id.AppendElementString("headlight"))
{
  publish_simple_task();
  publish_skydome_task();

  CLOG_DEBUG(LOG_HYDRA_RENDER, "%s", simple_task_id_.GetText());
  CLOG_DEBUG(LOG_HYDRA_RENDER, "%s", skydome_task_id_.GetText());
}

void LightTasksDelegate::publish_simple_task()
{
  pxr::HdContainerDataSourceHandle task_ds =
      pxr::HdLegacyTaskSchema::Builder()
          .SetFactory(
              pxr::HdRetainedTypedSampledDataSource<pxr::HdLegacyTaskFactorySharedPtr>::New(
                  pxr::HdMakeLegacyTaskFactory<pxr::HdxSimpleLightTask>()))
          .SetParameters(simple_task_params_ds_)
          .Build();

  task_scene_index_->AddPrims({{simple_task_id_,
                                pxr::HdPrimTypeTokens->task,
                                pxr::HdRetainedContainerDataSource::New(
                                    pxr::HdLegacyTaskSchema::GetSchemaToken(), task_ds)}});
}

void LightTasksDelegate::publish_skydome_task()
{
  const pxr::HdRprimCollection collection(pxr::HdTokens->geometry,
                                          pxr::HdReprSelector(pxr::HdReprTokens->smoothHull));
  const pxr::TfTokenVector render_tags = {pxr::HdRenderTagTokens->geometry};

  pxr::HdContainerDataSourceHandle task_ds =
      pxr::HdLegacyTaskSchema::Builder()
          .SetFactory(
              pxr::HdRetainedTypedSampledDataSource<pxr::HdLegacyTaskFactorySharedPtr>::New(
                  pxr::HdMakeLegacyTaskFactory<pxr::HdxSkydomeTask>()))
          .SetParameters(skydome_task_params_ds_)
          .SetCollection(
              pxr::HdRetainedTypedSampledDataSource<pxr::HdRprimCollection>::New(collection))
          .SetRenderTags(
              pxr::HdRetainedTypedSampledDataSource<pxr::TfTokenVector>::New(render_tags))
          .Build();

  task_scene_index_->AddPrims({{skydome_task_id_,
                                pxr::HdPrimTypeTokens->task,
                                pxr::HdRetainedContainerDataSource::New(
                                    pxr::HdLegacyTaskSchema::GetSchemaToken(), task_ds)}});
}

pxr::HdTaskSharedPtr LightTasksDelegate::simple_task()
{
  return render_index_->GetTask(simple_task_id_);
}

pxr::HdTaskSharedPtr LightTasksDelegate::skydome_task()
{
  /* Note that this task is intended to be the first "Render Task",
   * so that the AOV's are properly cleared, however it
   * does not spawn a HdRenderPass. */
  return render_index_->GetTask(skydome_task_id_);
}

void LightTasksDelegate::set_camera(pxr::SdfPath const &camera_id)
{
  if (simple_task_params_.cameraPath == camera_id && skydome_task_params_.camera == camera_id) {
    return;
  }
  simple_task_params_.cameraPath = camera_id;
  skydome_task_params_.camera = camera_id;
  task_scene_index_->DirtyPrims(
      {{simple_task_id_, pxr::HdLegacyTaskSchema::GetParametersLocator()},
       {skydome_task_id_, pxr::HdLegacyTaskSchema::GetParametersLocator()}});
}

void LightTasksDelegate::set_headlight(const bool enabled)
{
  /* USDNODES: a simple light in camera space, the light Storm's simple light task gives every
   * surface (as usdview's and UsdImagingGL's default lighting). */
  if (enabled == headlight_) {
    return;
  }
  headlight_ = enabled;
  if (!enabled) {
    task_scene_index_->RemovePrims({headlight_id_});
    return;
  }
  pxr::GlfSimpleLight light;
  light.SetIsCameraSpaceLight(true);
  light.SetPosition(pxr::GfVec4f(0.0f, 0.0f, 0.0f, 1.0f));
  light.SetDiffuse(pxr::GfVec4f(0.9f, 0.9f, 0.9f, 1.0f));
  light.SetAmbient(pxr::GfVec4f(0.15f, 0.15f, 0.15f, 1.0f));
  light.SetSpecular(pxr::GfVec4f(0.1f, 0.1f, 0.1f, 1.0f));
  light.SetHasShadow(false);
  pxr::HdxShadowParams shadow_params;
  shadow_params.enabled = false;
  pxr::HdContainerDataSourceHandle light_ds = pxr::HdRetainedContainerDataSource::New(
      pxr::HdLightTokens->params,
      pxr::HdRetainedTypedSampledDataSource<pxr::GlfSimpleLight>::New(light),
      pxr::HdLightTokens->shadowParams,
      pxr::HdRetainedTypedSampledDataSource<pxr::HdxShadowParams>::New(shadow_params));
  task_scene_index_->AddPrims(
      {{headlight_id_,
        pxr::HdPrimTypeTokens->simpleLight,
        pxr::HdRetainedContainerDataSource::New(
            pxr::HdLightSchema::GetSchemaToken(),
            light_ds,
            pxr::HdXformSchema::GetSchemaToken(),
            pxr::HdXformSchema::Builder()
                .SetMatrix(pxr::HdRetainedTypedSampledDataSource<pxr::GfMatrix4d>::New(
                    pxr::GfMatrix4d(1.0)))
                .Build())}});
}

void LightTasksDelegate::set_viewport(pxr::GfVec4d const &viewport)
{
  if (skydome_task_params_.viewport == viewport) {
    return;
  }
  skydome_task_params_.viewport = viewport;
  task_scene_index_->DirtyPrims(
      {{skydome_task_id_, pxr::HdLegacyTaskSchema::GetParametersLocator()}});
}

}  // namespace blender::render::hydra
