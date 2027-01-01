#ifndef FF9_UI_ASSETS_H
#define FF9_UI_ASSETS_H

enum {
    FF9_UI_PORTRAIT, FF9_UI_ICON, FF9_UI_QUADMIST,
    FF9_UI_FACE_COUNT = 13,
    FF9_UI_HAND = 1,
    FF9_UI_STATUS_FIRST = 131, FF9_UI_STATUS_COUNT = 24,
    FF9_UI_EQUIP_FIRST = 249, FF9_UI_EQUIP_COUNT = 5,
    FF9_UI_ITEM_FIRST = 256, FF9_UI_ITEM_SHAPES = 36, FF9_UI_ITEM_COLORS = 16,
    FF9_UI_ICON_LIMIT = FF9_UI_ITEM_FIRST + FF9_UI_ITEM_SHAPES * FF9_UI_ITEM_COLORS,
    FF9_UI_QM_CARD_FIRST = 0, FF9_UI_QM_CARD_COUNT = 100,
    FF9_UI_QM_FRAME_PLAYER = 100,
    FF9_UI_QM_FRAME_ENEMY = 101,
    FF9_UI_QM_CARD_BACK = 102,
    FF9_UI_QM_BLOCK_A = 103,
    FF9_UI_QM_BLOCK_B = 104,
    FF9_UI_QM_ARROW_FIRST = 105, FF9_UI_QM_ARROW_COUNT = 8,
    FF9_UI_QM_BOARD = 113,
    FF9_UI_QM_COUNT = 114
};

/* Color variants shared by the native item table, Steam item table and Icon
 * Atlas. Color 15 is the disabled version in both renderers. */
static const unsigned short ff9_ui_item_colors[FF9_UI_ITEM_SHAPES] = {
    0x8001, 0x9041, 0x8001, 0xaa29, 0x8009, 0x9069, 0xa049, 0x8001,
    0x9019, 0x808d, 0x8a25, 0x8015, 0x8001, 0xc08e, 0x8b04, 0x9396,
    0x930a, 0xc10e, 0xcf41, 0x994c, 0xcc4e, 0xf5ff, 0x8344, 0x86e8,
    0x8d5d, 0x8208, 0x8200, 0x8202, 0x8108, 0xd51e, 0x8001, 0xc300,
    0x800c, 0xc83e, 0x8004, 0x9008
};

static inline int ff9_ui_item_sprite(unsigned shape, unsigned color) {
    if (shape >= FF9_UI_ITEM_SHAPES || color >= FF9_UI_ITEM_COLORS ||
        !(ff9_ui_item_colors[shape] & (1u << color)))
        return -1;
    return FF9_UI_ITEM_FIRST + shape * FF9_UI_ITEM_COLORS + color;
}

#ifdef FF9_UI_ASSET_NAMES
#include <stdio.h>

static inline int ff9_ui_sprite_name(int category, int id, char name[24]) {
    if (category == FF9_UI_PORTRAIT && (unsigned)id < FF9_UI_FACE_COUNT)
        snprintf(name, 24, "face%02d", id);
    else if (category == FF9_UI_QUADMIST && (unsigned)id < FF9_UI_QM_COUNT) {
        if (id < FF9_UI_QM_CARD_COUNT)
            snprintf(name, 24, "card_%02d", id);
        else if (id == FF9_UI_QM_FRAME_PLAYER)
            snprintf(name, 24, "card_player_frame");
        else if (id == FF9_UI_QM_FRAME_ENEMY)
            snprintf(name, 24, "card_opponent_frame");
        else if (id == FF9_UI_QM_CARD_BACK)
            snprintf(name, 24, "card_back");
        else if (id == FF9_UI_QM_BLOCK_A)
            snprintf(name, 24, "block_a");
        else if (id == FF9_UI_QM_BLOCK_B)
            snprintf(name, 24, "block_b");
        else if (id >= FF9_UI_QM_ARROW_FIRST && id < FF9_UI_QM_ARROW_FIRST + FF9_UI_QM_ARROW_COUNT) {
            static const char *const arrows[FF9_UI_QM_ARROW_COUNT] = {
                "card_arrow_top", "card_arrow_righttop", "card_arrow_right", "card_arrow_rightbuttom",
                "card_arrow_buttom", "card_arrow_leftbuttom", "card_arrow_left", "card_arrow_lefttop"
            };
            snprintf(name, 24, "%s", arrows[id - FF9_UI_QM_ARROW_FIRST]);
        } else if (id == FF9_UI_QM_BOARD)
            snprintf(name, 24, "card_mg");
        else
            return 0;
    } else if (category != FF9_UI_ICON)
        return 0;
    else if (id == FF9_UI_HAND)
        snprintf(name, 24, "cursor_hand_choice");
    else if (id >= FF9_UI_STATUS_FIRST && id < FF9_UI_STATUS_FIRST + FF9_UI_STATUS_COUNT) {
        static const unsigned char status[] = {
            22, 23, 11, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21
        };
        snprintf(name, 24, "icon_status_%02u", (unsigned)status[id - FF9_UI_STATUS_FIRST]);
    } else if (id >= FF9_UI_EQUIP_FIRST && id < FF9_UI_EQUIP_FIRST + FF9_UI_EQUIP_COUNT)
        snprintf(name, 24, "icon_equip_%d", id - FF9_UI_EQUIP_FIRST);
    else if (id >= FF9_UI_ITEM_FIRST && id < FF9_UI_ICON_LIMIT) {
        int shape = (id - FF9_UI_ITEM_FIRST) / FF9_UI_ITEM_COLORS;
        int color = (id - FF9_UI_ITEM_FIRST) % FF9_UI_ITEM_COLORS;
        if (ff9_ui_item_sprite(shape, color) < 0)
            return 0;
        snprintf(name, 24, "item%02d_%02d", shape, color);
    } else
        return 0;
    return 1;
}
#endif

#endif
