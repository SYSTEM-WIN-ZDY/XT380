#pragma once

#include "css_length.h"

namespace litehtml
{
constexpr unsigned grid_max_tracks = 256;
constexpr unsigned grid_max_line = 256;

enum grid_breadth_kind
{
    grid_breadth_auto,
    grid_breadth_min_content,
    grid_breadth_max_content,
    grid_breadth_length,
    grid_breadth_flex
};

struct grid_breadth
{
    grid_breadth_kind kind = grid_breadth_auto;
    css_length value;
    float factor = 0;
};

struct grid_track
{
    grid_breadth min;
    grid_breadth max;
};

using grid_track_vector = vector<grid_track>;

enum grid_auto_repeat
{
    grid_repeat_none,
    grid_repeat_auto_fill,
    grid_repeat_auto_fit
};

struct grid_track_list
{
    grid_track_vector tracks;
    grid_auto_repeat auto_repeat = grid_repeat_none;
    // Numeric repeat is expanded by the parser. An auto-repeat pattern occurs
    // exactly once in tracks; layout expands this [start, start+length) range.
    size_t repeat_start = 0;
    size_t repeat_length = 0;
};

enum grid_line_kind
{
    grid_line_auto,
    grid_line_number,
    grid_line_span
};

struct grid_line
{
    grid_line_kind kind = grid_line_auto;
    int value = 0;
};

enum grid_alignment
{
    grid_align_auto,
    grid_align_normal,
    grid_align_stretch,
    grid_align_start,
    grid_align_end,
    grid_align_center
};

enum grid_auto_flow
{
    grid_flow_row = 0,
    grid_flow_column = 1,
    grid_flow_dense = 2
};

// These parsers accept normalized component-value tokens. They validate the
// entire declaration before replacing output. Named lines/areas, subgrid,
// fit-content and nested repeat are outside the supported grammar.
bool parse_grid_track_list(const css_token_vector& tokens, grid_track_list& result);
bool parse_grid_auto_tracks(const css_token_vector& tokens, grid_track_vector& result);
bool parse_grid_line(const css_token_vector& tokens, grid_line& result);
bool parse_grid_placement(const css_token_vector& tokens, grid_line result[2]);
bool parse_grid_gap(const css_token_vector& tokens, css_length result[2]);
bool parse_grid_flow(const css_token_vector& tokens, grid_auto_flow& result);
bool parse_grid_alignment(const css_token_vector& tokens, grid_alignment& result, bool allow_auto);
}
