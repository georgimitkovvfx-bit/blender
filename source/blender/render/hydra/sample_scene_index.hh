/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/* USDNODES: a sample of the instances of dense point instancers, for one engine (USD Nodes plan
 * 34 > G). A real-time renderer draws a scatter of 100 000 stand-ins as a wall; the stage it shares
 * with path tracers keeps every instance. */

#include <map>
#include <mutex>

#include <pxr/base/vt/array.h>
#include <pxr/imaging/hd/filteringSceneIndex.h>

PXR_NAMESPACE_OPEN_SCOPE

TF_DECLARE_WEAK_AND_REF_PTRS(BlenderSampleSceneIndex);

class BlenderSampleSceneIndex final : public HdSingleInputFilteringSceneIndexBase {
 private:
  /* Point instancer -> the share of its instances that is drawn. */
  std::map<SdfPath, double> shares_;
  /* Their masks, made once per change of the instancer (GetPrim is called from many threads). */
  mutable std::map<SdfPath, VtArray<bool>> masks_;
  mutable std::mutex mutex_;

 public:
  static BlenderSampleSceneIndexRefPtr New(const HdSceneIndexBaseRefPtr &input);

  /** The instancers drawn in part; every other one is drawn whole. */
  void set_shares(const std::map<SdfPath, double> &shares);

  HdSceneIndexPrim GetPrim(const SdfPath &path) const override;
  SdfPathVector GetChildPrimPaths(const SdfPath &path) const override;

 protected:
  BlenderSampleSceneIndex(const HdSceneIndexBaseRefPtr &input);

  void _PrimsAdded(const HdSceneIndexBase &sender,
                   const HdSceneIndexObserver::AddedPrimEntries &entries) override;
  void _PrimsRemoved(const HdSceneIndexBase &sender,
                     const HdSceneIndexObserver::RemovedPrimEntries &entries) override;
  void _PrimsDirtied(const HdSceneIndexBase &sender,
                     const HdSceneIndexObserver::DirtiedPrimEntries &entries) override;
};

PXR_NAMESPACE_CLOSE_SCOPE
