/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/* USDNODES: see sample_scene_index.hh. */

#include "sample_scene_index.hh"

#include <algorithm>
#include <cstdint>

#include <pxr/imaging/hd/instancerTopologySchema.h>
#include <pxr/imaging/hd/overlayContainerDataSource.h>
#include <pxr/imaging/hd/retainedDataSource.h>

PXR_NAMESPACE_OPEN_SCOPE

BlenderSampleSceneIndexRefPtr BlenderSampleSceneIndex::New(const HdSceneIndexBaseRefPtr &input)
{
  return TfCreateRefPtr(new BlenderSampleSceneIndex(input));
}

BlenderSampleSceneIndex::BlenderSampleSceneIndex(const HdSceneIndexBaseRefPtr &input)
    : HdSingleInputFilteringSceneIndexBase(input)
{
}

void BlenderSampleSceneIndex::set_shares(const std::map<SdfPath, double> &shares)
{
  if (shares == shares_) {
    return;
  }
  HdSceneIndexObserver::DirtiedPrimEntries dirtied;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    std::map<SdfPath, double> touched = shares_;
    touched.insert(shares.begin(), shares.end());
    for (const auto &entry : touched) {
      dirtied.emplace_back(entry.first, HdInstancerTopologySchema::GetDefaultLocator());
    }
    shares_ = shares;
    masks_.clear();
  }
  _SendPrimsDirtied(dirtied);
}

/* Evenly spread and always the same, so a picture does not flicker between changes: a multiplicative
 * hash of the index. */
static bool is_drawn(const size_t index, const double share)
{
  return double(uint32_t(index) * 2654435761u) < share * 4294967296.0;
}

HdSceneIndexPrim BlenderSampleSceneIndex::GetPrim(const SdfPath &path) const
{
  HdSceneIndexPrim prim = _GetInputSceneIndex()->GetPrim(path);
  if (!prim.dataSource) {
    return prim;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  const auto share = shares_.find(path);
  if (share == shares_.end()) {
    return prim;
  }
  auto mask = masks_.find(path);
  if (mask == masks_.end()) {
    const HdInstancerTopologySchema topology = HdInstancerTopologySchema::GetFromParent(prim.dataSource);
    if (!topology) {
      return prim;
    }
    size_t count = 0;
    HdIntArrayVectorSchema indices = topology.GetInstanceIndices();
    for (size_t i = 0; indices && i < indices.GetNumElements(); i++) {
      for (const int index : indices.GetElement(i)->GetTypedValue(0.0f)) {
        count = std::max(count, size_t(index) + 1);
      }
    }
    /* The instancer's own mask (hidden and deactivated instances) stays. */
    VtArray<bool> own;
    if (const HdBoolArrayDataSourceHandle source = topology.GetMask()) {
      own = source->GetTypedValue(0.0f);
    }
    VtArray<bool> drawn(count);
    for (size_t i = 0; i < count; i++) {
      drawn[i] = (own.empty() || (i < own.size() && own[i])) && is_drawn(i, share->second);
    }
    mask = masks_.emplace(path, std::move(drawn)).first;
  }
  prim.dataSource = HdOverlayContainerDataSource::New(
      HdRetainedContainerDataSource::New(
          HdInstancerTopologySchema::GetSchemaToken(),
          HdRetainedContainerDataSource::New(
              HdInstancerTopologySchemaTokens->mask,
              HdRetainedTypedSampledDataSource<VtArray<bool>>::New(mask->second))),
      prim.dataSource);
  return prim;
}

SdfPathVector BlenderSampleSceneIndex::GetChildPrimPaths(const SdfPath &path) const
{
  return _GetInputSceneIndex()->GetChildPrimPaths(path);
}

void BlenderSampleSceneIndex::_PrimsAdded(const HdSceneIndexBase & /*sender*/,
                                          const HdSceneIndexObserver::AddedPrimEntries &entries)
{
  {
    std::lock_guard<std::mutex> lock(mutex_);
    masks_.clear();
  }
  _SendPrimsAdded(entries);
}

void BlenderSampleSceneIndex::_PrimsRemoved(const HdSceneIndexBase & /*sender*/,
                                            const HdSceneIndexObserver::RemovedPrimEntries &entries)
{
  {
    std::lock_guard<std::mutex> lock(mutex_);
    masks_.clear();
  }
  _SendPrimsRemoved(entries);
}

void BlenderSampleSceneIndex::_PrimsDirtied(const HdSceneIndexBase & /*sender*/,
                                            const HdSceneIndexObserver::DirtiedPrimEntries &entries)
{
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const HdSceneIndexObserver::DirtiedPrimEntry &entry : entries) {
      masks_.erase(entry.primPath);
    }
  }
  _SendPrimsDirtied(entries);
}

PXR_NAMESPACE_CLOSE_SCOPE
