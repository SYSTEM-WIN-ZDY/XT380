#pragma once

#include "render_block.h"

namespace litehtml
{
class render_item_grid : public render_item_block
{
    bool m_intrinsic_probe = false;
    std::vector<std::shared_ptr<render_item>> m_source_children;
    pixel_t _render(pixel_t x, pixel_t y, const containing_block_context &containing_block_size,
                    formatting_context *fmt_ctx, bool second_pass) override;
    pixel_t _render_content(pixel_t x, pixel_t y, bool second_pass, const containing_block_context &self_size,
                            formatting_context *fmt_ctx) override;
    pixel_t render_fallback(const containing_block_context &self_size, formatting_context *fmt_ctx);

public:
    explicit render_item_grid(std::shared_ptr<element> source) : render_item_block(std::move(source)) {}

    std::shared_ptr<render_item> clone() override
    {
        return std::make_shared<render_item_grid>(src_el());
    }

    std::shared_ptr<render_item> init() override;
    pixel_t get_first_baseline() override;
    pixel_t get_last_baseline() override;
};
}
