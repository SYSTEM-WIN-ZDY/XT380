#pragma once

#include "stb_ttf.h"
#include <fs/vfs/vfs.h>

// Published as a pending load before VFS work, so quiescent exit can reclaim it.
struct TTFLoadedFont
{
    char          *buffer;
    size_t         allocation_size, file_size;
    vfs_node_t     node;
    stbtt_fontinfo info;
};

int  ttf_load_trusted_font(uint32_t role, TTFLoadedFont *font);
void ttf_free_font_file(TTFLoadedFont *font);
