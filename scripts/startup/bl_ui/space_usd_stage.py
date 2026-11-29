# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

# USDNODES: the USD Stage editor (source/blender/editors/space_usd_stage). Its content is add-ons':
# panels with `bl_space_type = 'USD_STAGE'` and `bl_region_type = 'WINDOW'`. Here only the header,
# and a line that says so while no add-on has registered a panel.

import bpy
from bpy.types import Header, Panel


class USD_STAGE_HT_header(Header):
    bl_space_type = 'USD_STAGE'

    def draw(self, _context):
        layout = self.layout
        layout.template_header()
        layout.label(text="USD Stage")


class USD_STAGE_PT_empty(Panel):
    bl_space_type = 'USD_STAGE'
    bl_region_type = 'WINDOW'
    bl_label = "USD Stage"
    bl_options = {'HIDE_HEADER'}

    @classmethod
    def poll(cls, _context):
        # Shown only while this is the editor's one panel (add-ons' panels may derive from others).
        pending = list(Panel.__subclasses__())
        while pending:
            panel = pending.pop()
            pending.extend(panel.__subclasses__())
            if (
                    panel is not cls and
                    getattr(panel, "bl_space_type", "") == 'USD_STAGE' and
                    getattr(panel, "is_registered", False)
            ):
                return False
        return True

    def draw(self, _context):
        self.layout.label(text="No add-on shows a USD stage here", icon='INFO')


classes = (
    USD_STAGE_HT_header,
    USD_STAGE_PT_empty,
)

if __name__ == "__main__":  # only for live edit.
    from bpy.utils import register_class
    for cls in classes:
        register_class(cls)
