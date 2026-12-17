#pragma once

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum TerminalCellFlags
{
    TERMINAL_UNDERLINE = 1,
    TERMINAL_STRIKE    = 2,
    TERMINAL_ARROW     = 4,
};

struct TerminalCell
{
    uint32_t fg, bg;
    char     text[5];
    uint8_t  width, flags;
};

struct TerminalRow
{
    int  used;
    bool wrapped;
};

// Keep characters rather than window pixels: changing the window width can
// then reflow soft wraps without losing explicit newlines, colors or wide glyphs.
struct TerminalScreen
{
    TerminalCell *cells;
    TerminalRow  *lines;
    int           columns, rows;

    TerminalCell &at(int row, int column)
    {
        return cells[(size_t)row * columns + column];
    }

    void release()
    {
        free(cells);
        free(lines);
        cells   = NULL;
        lines   = NULL;
        columns = rows = 0;
    }

    bool allocate(int width, int height, const TerminalCell &blank)
    {
        if (width < 1 || height < 1 || (size_t)width > (size_t)-1 / height / sizeof(TerminalCell)) return false;
        cells = (TerminalCell *)malloc((size_t)width * height * sizeof(TerminalCell));
        lines = (TerminalRow *)calloc(height, sizeof(TerminalRow));
        if (!cells || !lines)
        {
            release();
            return false;
        }
        columns = width;
        rows    = height;
        for (size_t i = 0; i < (size_t)width * height; ++i)
            cells[i] = blank;
        return true;
    }

    void clear_row(int row, const TerminalCell &blank)
    {
        for (int column = 0; column < columns; ++column)
            at(row, column) = blank;
        lines[row] = {};
    }

    void scroll_up(int top, int bottom, int count, const TerminalCell &blank)
    {
        int remaining = bottom - top + 1 - count;
        if (remaining > 0)
        {
            memmove(&at(top, 0), &at(top + count, 0), (size_t)remaining * columns * sizeof(TerminalCell));
            memmove(lines + top, lines + top + count, (size_t)remaining * sizeof(TerminalRow));
        }
        for (int row = bottom - count + 1; row <= bottom; ++row)
            clear_row(row, blank);
    }

    void scroll_down(int top, int bottom, int count, const TerminalCell &blank)
    {
        int remaining = bottom - top + 1 - count;
        if (remaining > 0)
        {
            memmove(&at(top + count, 0), &at(top, 0), (size_t)remaining * columns * sizeof(TerminalCell));
            memmove(lines + top + count, lines + top, (size_t)remaining * sizeof(TerminalRow));
        }
        for (int row = top; row < top + count; ++row)
            clear_row(row, blank);
    }

    bool resize(int width, int height, int &cursor_row, int &cursor_column, bool &pending_wrap,
                const TerminalCell &blank)
    {
        if (width == columns && height == rows) return true;
        TerminalScreen replacement = {};
        if (!replacement.allocate(width, height, blank)) return false;
        if (!cells)
        {
            *this      = replacement;
            cursor_row = cursor_column = 0;
            pending_wrap               = false;
            return true;
        }

        // The intermediate grid also holds rows pushed above the new viewport.
        // Publish the replacement only after every allocation has succeeded.
        // A wide glyph can leave one unused column on each wrapped row.
        int            usable   = width > 1 ? width - 1 : 1;
        size_t         capacity = (size_t)rows + ((size_t)columns * rows + usable - 1) / usable + 1;
        TerminalScreen reflow   = {};
        if (capacity > 0x7fffffff || !reflow.allocate(width, (int)capacity, blank))
        {
            replacement.release();
            return false;
        }
        int last_row = cursor_row;
        for (int row = 0; row < rows; ++row)
            if (lines[row].used > 0) last_row = row > last_row ? row : last_row;

        int target_row = 0, target_column = 0;
        int mapped_row = 0, mapped_column = 0;
        int cursor_offset = pending_wrap ? lines[cursor_row].used : cursor_column;
        for (int row = 0; row <= last_row; ++row)
        {
            int used = lines[row].used;
            if (row == cursor_row && used < cursor_offset) used = cursor_offset;
            for (int column = 0; column < used;)
            {
                TerminalCell cell        = at(row, column);
                int          source_span = cell.width == 2 ? 2 : 1;
                int          span        = source_span > width ? width : source_span;
                if (target_column + span > width)
                {
                    reflow.lines[target_row].wrapped = true;
                    ++target_row;
                    target_column = 0;
                }
                if (row == cursor_row && column <= cursor_offset && cursor_offset < column + source_span)
                {
                    mapped_row    = target_row;
                    mapped_column = target_column + cursor_offset - column;
                }
                reflow.at(target_row, target_column) = cell;
                if (span == 2)
                {
                    TerminalCell continuation                = cell;
                    continuation.width                       = 0;
                    continuation.text[0]                     = 0;
                    reflow.at(target_row, target_column + 1) = continuation;
                }
                target_column                 += span;
                reflow.lines[target_row].used  = target_column;
                column                        += source_span;
            }
            if (row == cursor_row && cursor_offset >= used)
            {
                mapped_row    = target_row;
                mapped_column = target_column;
            }
            if (!lines[row].wrapped && row < last_row)
            {
                ++target_row;
                target_column = 0;
            }
        }

        int first = target_row + 1 > height ? target_row + 1 - height : 0;
        if (first > mapped_row) first = mapped_row;
        int copied = target_row + 1 - first;
        if (copied > height) copied = height;
        memcpy(replacement.cells, &reflow.at(first, 0), (size_t)copied * width * sizeof(TerminalCell));
        memcpy(replacement.lines, reflow.lines + first, (size_t)copied * sizeof(TerminalRow));
        cursor_row    = mapped_row - first;
        pending_wrap  = mapped_column >= width;
        cursor_column = pending_wrap ? width - 1 : mapped_column;
        release();
        reflow.release();
        *this = replacement;
        return true;
    }
};
