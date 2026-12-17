#pragma once
#include <graphics/sheet.h>

extern SHEET *permission_ct_sheet_img;
void graphics_permissions_initialize();
void graphics_permissions_poll();
bool graphics_permissions_active();
bool graphics_permissions_mouse();
