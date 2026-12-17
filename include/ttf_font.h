#pragma once

#include <stdint.h>
#include <xtext.h>

struct stbtt_fontinfo;

// An operation pins its immutable face until both layout passes have finished.
// The ticket is private to the manager and is reclaimed on quiescent process exit.
struct TTFFontFace
{
    stbtt_fontinfo *info;
    uint64_t        generation;
    uint32_t        role;
    void           *ticket;
};

int     ttf_font_acquire(uint32_t role, TTFFontFace *face);
int     ttf_font_acquire_specified(void *owner, void *image, uint64_t handle, TTFFontFace *face);
void    ttf_font_release(TTFFontFace *face);
int     ttf_font_load(void *owner, void *image, uint64_t address, const char *name, XTTF *font);
int     ttf_font_unload(void *owner, void *image, uint64_t handle);
int64_t ttf_font_lifecycle_user(const XTextRequestV2 *request);
void    ttf_font_process_exit(void *owner);
void    ttf_font_process_exec(void *owner, void *old_image);
int     ttf_font_process_fork(void *parent, void *child, void *child_image);
void    ttf_text_forget_font(const unsigned char *data, uint64_t generation);
