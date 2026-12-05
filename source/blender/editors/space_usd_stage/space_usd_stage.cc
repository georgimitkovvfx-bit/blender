/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup spusdstage
 *
 * USDNODES: the *USD Stage* editor (USD Nodes plan 29 › D, ADR 0085): an area of its own for what
 * add-ons show of a USD stage — its prim tree (`_bpy_tree_view`), a prim's details.
 *
 * It has no content of its own: a header, and a main region that draws the panels registered for
 * it (`bl_space_type = 'USD_STAGE'`, `bl_region_type = 'WINDOW'`). The editor exists so that such
 * panels can have a whole area, docked like the Outliner, instead of a sidebar of another editor.
 */

#include "BLI_listbase.hh"
#include "BLI_string.hh"

#include "BKE_screen.hh"

#include "DNA_space_types.h"
#include "DNA_userdef_types.h"

#include "ED_screen.hh"
#include "ED_space_api.hh"

#include "MEM_guardedalloc.h"

#include "WM_api.hh"
#include "WM_types.hh"

#include "UI_interface.hh"
#include "UI_view2d.hh"

#include "BLO_read_write.hh"

namespace blender {

static SpaceLink *usd_stage_create(const ScrArea * /*area*/, const Scene * /*scene*/)
{
  SpaceUSDStage *space = MEM_new<SpaceUSDStage>("usd stage space");
  space->spacetype = SPACE_USD_STAGE;

  {
    ARegion *region = BKE_area_region_new();
    BLI_addtail(&space->regionbase, region);
    region->regiontype = RGN_TYPE_HEADER;
    region->alignment = (U.uiflag & USER_HEADER_BOTTOM) ? RGN_ALIGN_BOTTOM : RGN_ALIGN_TOP;
  }
  {
    ARegion *region = BKE_area_region_new();
    BLI_addtail(&space->regionbase, region);
    region->regiontype = RGN_TYPE_WINDOW;
  }
  return reinterpret_cast<SpaceLink *>(space);
}

static void usd_stage_free(SpaceLink * /*sl*/) {}

static void usd_stage_init(wmWindowManager * /*wm*/, ScrArea * /*area*/) {}

static SpaceLink *usd_stage_duplicate(SpaceLink *sl)
{
  return reinterpret_cast<SpaceLink *>(MEM_dupalloc(reinterpret_cast<SpaceUSDStage *>(sl)));
}

static void usd_stage_blend_write(BlendWriter *writer, SpaceLink *sl)
{
  writer->write_struct_cast<SpaceUSDStage>(sl);
}

static void usd_stage_operatortypes() {}

static void usd_stage_keymap(wmKeyConfig * /*keyconf*/) {}

/* -------------------------------------------------------------------- */
/** \name Main Region
 * \{ */

static void usd_stage_main_region_init(wmWindowManager *wm, ARegion *region)
{
  region->v2d.scroll = V2D_SCROLL_RIGHT | V2D_SCROLL_VERTICAL_HIDE;
  ED_region_panels_init(wm, region);
}

static void usd_stage_main_region_layout(const bContext *C, ARegion *region)
{
  ED_region_panels_layout(C, region);
}

static void usd_stage_main_region_draw(const bContext *C, ARegion *region)
{
  ED_region_panels(C, region);
}

static void usd_stage_main_region_listener(const wmRegionListenerParams *params)
{
  /* What the panels show is an add-on's (a stage cooked from nodes): drawn again on the changes
   * such a stage can follow. Add-ons tag the region themselves for changes Blender does not know. */
  switch (params->notifier->category) {
    case NC_SCENE:
    case NC_NODE:
    case NC_OBJECT:
    case NC_SPACE:
    case NC_SCREEN:
    case NC_WINDOW:
    case NC_WM:
    case NC_ID:
      ED_region_tag_redraw(params->region);
      break;
    default:
      break;
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Header Region
 * \{ */

static void usd_stage_header_region_init(wmWindowManager * /*wm*/, ARegion *region)
{
  ED_region_header_init(region);
}

static void usd_stage_header_region_draw(const bContext *C, ARegion *region)
{
  ED_region_header(C, region);
}

static void usd_stage_header_region_listener(const wmRegionListenerParams * /*params*/) {}

/** \} */

void ED_spacetype_usd_stage()
{
  std::unique_ptr<SpaceType> st = std::make_unique<SpaceType>();
  ARegionType *art;

  st->spaceid = SPACE_USD_STAGE;
  STRNCPY(st->name, "USD Stage");
  st->struct_size = sizeof(SpaceUSDStage);

  st->create = usd_stage_create;
  st->free = usd_stage_free;
  st->init = usd_stage_init;
  st->duplicate = usd_stage_duplicate;
  st->operatortypes = usd_stage_operatortypes;
  st->keymap = usd_stage_keymap;
  st->blend_write = usd_stage_blend_write;

  /* regions: main window */
  art = MEM_new_zeroed<ARegionType>("spacetype usd stage region");
  art->regionid = RGN_TYPE_WINDOW;
  art->init = usd_stage_main_region_init;
  art->layout = usd_stage_main_region_layout;
  art->draw = usd_stage_main_region_draw;
  art->listener = usd_stage_main_region_listener;
  art->keymapflag = ED_KEYMAP_UI;
  BLI_addhead(&st->regiontypes, art);

  /* regions: header */
  art = MEM_new_zeroed<ARegionType>("spacetype usd stage region");
  art->regionid = RGN_TYPE_HEADER;
  art->prefsizey = HEADERY;
  art->keymapflag = ED_KEYMAP_UI | ED_KEYMAP_VIEW2D | ED_KEYMAP_HEADER;
  art->init = usd_stage_header_region_init;
  art->draw = usd_stage_header_region_draw;
  art->listener = usd_stage_header_region_listener;
  BLI_addhead(&st->regiontypes, art);

  BKE_spacetype_register(std::move(st));
}

}  // namespace blender
