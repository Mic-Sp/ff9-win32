#ifndef PORT_UI_SPRITE_H
#define PORT_UI_SPRITE_H

#if defined(_WIN32) && defined(PORT_SINGLE_SCREEN)
#include "ff9_ui_assets.h"

/* Crop rows are expressed in native pixels so a split sprite samples the
 * same logical point on both quads. Span zero uses the complete replacement. */
void port_ui_tag_sprite(const void *packet, int category, int id, int row, int span);

static inline void port_ui_tag_builtin_sprite(const void *packet, int id) {
    if (id == FF9_UI_HAND ||
        (id >= FF9_UI_STATUS_FIRST && id < FF9_UI_STATUS_FIRST + FF9_UI_STATUS_COUNT) ||
        (id >= FF9_UI_EQUIP_FIRST && id < FF9_UI_EQUIP_FIRST + FF9_UI_EQUIP_COUNT))
        port_ui_tag_sprite(packet, FF9_UI_ICON, id, 0, 0);
}
#endif

#endif
