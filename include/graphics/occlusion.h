#pragma once

#include <graphics/accel2d.h>

namespace gpu {
// A conservative CPU plan over immutable private layer captures. Only a tile
// whose EVERY pixel is covered by alpha=255 may hide an earlier layer. It does
// not borrow pixels, allocate, or change compositing/Peek blend semantics.
class OcclusionGrid {
  public:
    static constexpr uint32_t kTile = 32;
    struct Cursor
    {
        uint32_t row{}, column{};
        bool     done{};
    };

    bool initialize(G2DRect damage, uint32_t *storage, uint64_t capacity)
    {
        owners_ = nullptr;
        if (!damage.width || !damage.height || damage.x < 0 || damage.y < 0 ||
            uint64_t(damage.x) + damage.width > 8192 || uint64_t(damage.y) + damage.height > 8192 ||
            uint64_t(damage.width) * damage.height > 8U * 1024 * 1024)
            return false;
        damage_ = damage;
        columns_ = (damage.width + kTile - 1) / kTile;
        rows_ = (damage.height + kTile - 1) / kTile;
        if (!storage || capacity < uint64_t(columns_) * rows_) return false;
        owners_ = storage;
        for (uint32_t i = 0; i < columns_ * rows_; ++i) owners_[i] = 0;
        return true;
    }

    void cover(uint32_t layer, int32_t x, int32_t y, const G2DSurfaceView &view)
    {
        cover_tiles(layer, {x, y, view.desc.width, view.desc.height}, &view);
    }

    void cover_opaque(uint32_t layer, const G2DRect &bounds)
    {
        cover_tiles(layer, bounds, nullptr);
    }

    // Advance a COPY of the caller's cursor. Commit it only after the draw is
    // accepted: a PENDING operation must be retried without replaying a prefix.
    bool next(const G2DRect &bounds, uint32_t layer, Cursor &cursor, G2DRect &result) const
    {
        if (cursor.done || !bounds.width || !bounds.height) return false;
        if (!owners_)
        {
            cursor.done = true;
            result = bounds;
            return true;
        }
        const int64_t left = max(bounds.x, damage_.x), top = max(bounds.y, damage_.y);
        const int64_t right = min(int64_t(bounds.x) + bounds.width, int64_t(damage_.x) + damage_.width);
        const int64_t bottom = min(int64_t(bounds.y) + bounds.height, int64_t(damage_.y) + damage_.height);
        if (right <= left || bottom <= top)
        {
            cursor.done = true;
            return false;
        }
        const uint32_t first_col = (left - damage_.x) / kTile, last_col = (right - damage_.x + kTile - 1) / kTile;
        const uint32_t first_row = (top - damage_.y) / kTile, last_row = (bottom - damage_.y + kTile - 1) / kTile;
        uint32_t row = cursor.row < first_row ? first_row : cursor.row;
        uint32_t col = row == cursor.row && cursor.column > first_col ? cursor.column : first_col;
        for (; row < last_row; ++row, col = first_col)
            while (col < last_col)
            {
                if (!visible(row, col, layer)) { ++col; continue; }
                const uint32_t start = col++;
                while (col < last_col && visible(row, col, layer)) ++col;
                cursor.row = row;
                cursor.column = col;
                // Equal runs on later rows were already emitted as one rectangle.
                if (row > first_row && same_run(row - 1, start, col, first_col, last_col, layer)) continue;
                uint32_t end_row = row + 1;
                while (end_row < last_row && same_run(end_row, start, col, first_col, last_col, layer)) ++end_row;
                const int64_t x1 = max(left, int64_t(damage_.x) + start * kTile);
                const int64_t y1 = max(top, int64_t(damage_.y) + row * kTile);
                const int64_t x2 = min(right, int64_t(damage_.x) + col * kTile);
                const int64_t y2 = min(bottom, int64_t(damage_.y) + end_row * kTile);
                result = {int32_t(x1), int32_t(y1), uint32_t(x2 - x1), uint32_t(y2 - y1)};
                return true;
            }
        cursor.done = true;
        return false;
    }

  private:
    G2DRect   damage_{};
    uint32_t *owners_{};
    uint32_t  columns_{}, rows_{};
    static int64_t min(int64_t a, int64_t b) { return a < b ? a : b; }
    static int64_t max(int64_t a, int64_t b) { return a > b ? a : b; }
    void cover_tiles(uint32_t layer, const G2DRect &bounds, const G2DSurfaceView *view)
    {
        if (!owners_ || !layer) return;
        for (uint32_t row = 0; row < rows_; ++row)
        {
            const int32_t top = damage_.y + row * kTile;
            const uint32_t height = row + 1 == rows_ ? damage_.height - row * kTile : kTile;
            if (top < bounds.y || int64_t(top) + height > int64_t(bounds.y) + bounds.height) continue;
            for (uint32_t col = 0; col < columns_; ++col)
            {
                const int32_t left = damage_.x + col * kTile;
                const uint32_t width = col + 1 == columns_ ? damage_.width - col * kTile : kTile;
                if (left < bounds.x || int64_t(left) + width > int64_t(bounds.x) + bounds.width) continue;
                auto &owner = owners_[row * columns_ + col];
                if (owner < layer &&
                    (!view || tile_is_opaque(*view, uint32_t(int64_t(left) - bounds.x),
                                             uint32_t(int64_t(top) - bounds.y), width, height)))
                    owner = layer;
            }
        }
    }

    static bool tile_is_opaque(const G2DSurfaceView &view, uint32_t x, uint32_t y, uint32_t width, uint32_t height)
    {
        const auto *pixels = static_cast<const uint8_t *>(view.pixels) + uint64_t(y) * view.desc.stride_bytes +
                             uint64_t(x) * 4;
        for (uint32_t dy = 0; dy < height; ++dy)
        {
            const auto *row = pixels + uint64_t(dy) * view.desc.stride_bytes;
            for (uint32_t dx = 0; dx < width; ++dx)
                if (row[dx * 4 + 3] != 255) return false;
        }
        return true;
    }

    bool visible(uint32_t row, uint32_t col, uint32_t layer) const
    {
        return owners_[row * columns_ + col] <= layer;
    }
    bool same_run(uint32_t row, uint32_t start, uint32_t end, uint32_t first, uint32_t last, uint32_t layer) const
    {
        if ((start > first && visible(row, start - 1, layer)) || (end < last && visible(row, end, layer))) return false;
        for (uint32_t col = start; col < end; ++col)
            if (!visible(row, col, layer)) return false;
        return true;
    }
};
} // namespace gpu
