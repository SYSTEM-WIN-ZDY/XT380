# Live browser DOM integration

The existing BSD license in LICENSE continues to apply. XJ380 adds these small
integration APIs rather than depending on private engine layouts:

- `element::attributes`, `remove_attr` and `reset_styles` expose DOM attributes
  and let a document discard selectors from the previous stylesheet pass.
- Text data can be replaced in place. Script/style elements retain attributes,
  raw text children and parent links while remaining hidden for rendering.
  Script/style raw text and textarea/title RCDATA are not split into rendered
  word nodes. In particular, a textarea containing an escaped HTML template
  retains one text node instead of creating thousands of layout tokens.
- `document::rebuild()` reapplies styles and rebuilds the render tree without
  replacing DOM element identities. Old stylesheets and media lists are cleared
  before style/link nodes are parsed again, so mutations do not accumulate CSS.
- HTML fragments also work on detached parents, with initialized inherited
  styles and no assumption that a render item already exists. Textarea/title
  fragments use their RCDATA parsing context and retain a single text node.
- Interned string IDs have an explicit 32-bit signed underlying type: dynamic
  IDs are not confined to the range of the predefined enum constants. CSS
  `text-decoration: none` keeps its zero mask rather than shifting by -1.
- Flex containers register their render boxes for DOM geometry queries. Hidden
  and absolutely/fixed-positioned children do not consume space in flex lines;
  positioned children retain boxes for the normal positioned-layout pass.
- Percentage heights with an indefinite containing-block height remain auto.
  Replaced-image layout uses that resolved height state to preserve the image's
  intrinsic ratio, instead of treating a numeric height estimate as a CSS basis.
  Column flex passes preserve this distinction unless the container height or
  the item's used flex basis is definite. This follows the cases in
  [Flexbox section 9.8](https://www.w3.org/TR/css-flexbox-1/#definite-sizes) and
  avoids percentage-image feedback and a footer overlapping overflowing cards.
- CSS lengths accept typed `calc()`, `min()`, `max()` and `clamp()` trees.
  Font/viewport units bind during computed-style conversion; percentage terms
  remain deferred until the containing size is available, including indefinite
  height and flex-basis checks. Scalar multiplication/division is supported;
  dimensional products, division by zero and non-finite arithmetic are rejected.
  Math has a 256-node/32-nesting budget and resolved coordinates are bounded to
  +/-1 billion pixels. The single OS viewport supplies all `sv*`, `lv*` and `dv*`
  aliases; there is no separate mobile browser chrome viewport. Math operator
  whitespace is preserved while normalizing other component-value grammars.
  These integrations implement the length/percentage subset of
  [CSS Values section 10](https://www.w3.org/TR/css-values-4/#calc-func), not all
  Level 4 calculation constants or dimensional algebra.
- HTML encoding prescan preserves its exhausted-position sentinel when an
  attribute reaches EOF or the 1024-byte sniffing boundary, so it terminates
  instead of restarting at byte zero.
- Logical padding/margin/inset block/inline sides map to the engine's current
  horizontal-tb, LTR axes. They share physical cascade keys, including pending
  two-value variable shorthands, so declaration order and importance survive
  substitution. Other writing modes and logical borders are not implemented.
  Variable expansion follows each active dependency path, permits sibling reuse,
  and limits expansion to 64 levels and 8192 work items. See
  [logical box properties](https://www.w3.org/TR/css-logical-1/#box) and
  [variables in shorthands](https://www.w3.org/TR/css-variables-1/#variables-in-shorthands).
- Gradient preparation retains bounded original stops and repeat metadata;
  explicit zero positions, missing stops, monotonic fixup and midpoint hints
  survive preparation. Repeating gradients are sampled without expanding a
  potentially zero or tiny period into an unbounded list. Zero/subpixel periods
  use the premultiplied average described by
  [CSS Images repeating gradients](https://www.w3.org/TR/css-images-3/#repeating-gradients).
  Linear/radial layers propagate their interpolation metadata to the container.
  The native browser compiles background geometry with a local private-math
  adapter; the shared XAPI math ABI is unchanged.
- Grid has a local parser and render-item implementation, including `grid` and
  `inline-grid`, bounded numeric/auto repetition, fixed and fractional tracks,
  `minmax()`, row/column gaps, numeric lines and spans, implicit tracks and
  row/column auto placement. Items keep the original DOM and use independently
  contained boxes; inline grids participate in atomic painting and hit testing.
  A used-size override separates item stretching from the grid area's percentage
  basis, so percentage padding/margins still resolve against the area width.
  See [Grid item sizing](https://www.w3.org/TR/css-grid-1/#grid-item-sizing) and
  [Grid margins and padding](https://www.w3.org/TR/css-grid-1/#item-margins).
  This is a horizontal LTR subset: named lines/areas, subgrid, the grid/template
  shorthands and full intrinsic/baseline/alignment algorithms are not implemented.
  Cyclic percentage rows use auto contributions during intrinsic sizing; the
  full final percentage re-resolution pass is still missing. Grid-item static
  z-index stacking is also outside this integration.
  Parsing and layout cap tracks, items, occupancy work and nested measurement;
  exhausted layout budgets fall back to ordinary content flow without removing
  DOM nodes.
- Single-line column Flex containers keep their definite used cross size when
  descendants overflow, so stretched auto-width children and nested grids can
  reflow to the viewport. Intrinsic probes retain their own measurement mode;
  explicit item minimum widths still permit overflow. See
  [Flex cross sizing](https://www.w3.org/TR/css-flexbox-1/#cross-sizing).


- Empty DOM Text anchors have no layout box. Composite normal/nowrap Text nodes
  use render-only word/CJK/space tokens without changing their DOM identity or
  child-node order. Geometry unions those token boxes, and hit testing returns
  their real DOM parent. Preformatted/raw text retains its original semantics.
  Per-document construction budgets limit tokens to 50,000 and input to 4 MiB;
  an oversized node retains its complete single-leaf representation. Nested
  builds of another document do not consume the current document's budget.
- Inert template contents remain available to the DOM without participating in
  rendering, resource discovery or stylesheet collection.
- Pure 2D translate/translateX/translateY lists on absolute/fixed boxes use the
  same resolved geometry for painting, hit testing and DOM bounds. Percentage
  offsets use the border box. Other transform functions are unsupported; a
  mixed unsupported list is rejected as a whole. A separate fixed paint origin
  lets an embedder account for toolbar chrome independently of document scroll.

First-party page execution and DOM bindings live in
`user/browser/browser_js.cpp` and `browser_js_bootstrap.h`. They do not expose
kernel pointers or OS modules to JavaScript.
