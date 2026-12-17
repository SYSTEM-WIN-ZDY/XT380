# Browser binary64 math subset

These files are copied without modification from the official musl 1.2.5
release archive. `UPSTREAM.json` records the HTTPS source URL, archive SHA-256,
original paths and individual file SHA-256 hashes. This subset is linked only
through `user/browser/browser_js_math.c`; it replaces no global OS math symbol.

The exact imported license notices were reviewed. `tan.c`, `sin.c`, `cos.c`,
`__tan.c`, `__sin.c`, `__cos.c`, `__rem_pio2.c` and `__rem_pio2_large.c` carry
Sun Microsystems permission to use, copy, modify and distribute, provided the
notice is preserved. Each original notice remains in its source file. The
other imported files have no separate notice and are covered by the standard
MIT license in the included upstream `COPYRIGHT`, which explicitly explains
the license for such files. No GPL implementation or runtime is included.
The `pow.c`, `pow_data.*`, `exp.c`, `exp_data.*`, `log.c`, `log_data.*`, `log2.c`
and `log2_data.*` files separately identify Arm Limited copyright and SPDX MIT;
their notices are retained unchanged as well. Other imported Sun-origin files
(inverse trigonometric functions, cube root, expm1 and classic logarithms)
retain their individual permissive notices in full.

The dependency closure is self-contained: tangent/sine/cosine use polynomial
kernels plus multiword reduction with a fixed 2/pi table. Reduction calls the
included musl `floor` and `scalbn`, never the OS compatibility functions or host
libm. `fmod` performs integer significand subtraction with progress measured
by the finite binary64 exponent gap, rather than converting a quotient to an
integer or repeatedly subtracting from a floating-point value. Special values
are handled before reduction. No allocation, OS call or blocking operation is
performed. The adapter renames every defined symbol and disambiguates private
constants when including the unchanged files in a single C translation unit.
The imported `ceil` and table-driven `pow` also avoid the compatibility layer.
`pow` uses musl's non-FMA branch and its own prefixed overflow/domain helpers;
it does not call the host's log, exp, fma or integer-exponent implementation.
Square root uses the x86_64 SSE2 `sqrtsd` instruction in the first-party adapter.
The browser subset also covers every other double-valued libm function called
by the imported QuickJS core: inverse trigonometric and hyperbolic functions,
cube root, exponential and logarithmic functions, hypot, truncation and round.
Those dependencies use the same prefixed exp/log tables and error helpers.
`nearbyint` and its fenv dependencies are not imported because the QuickJS core
does not reference it and the imported dependency closure does not call it.
`browser_js_math_extra.h` scopes each additional source's private identifiers
and expression macros. Upstream files themselves remain byte-for-byte intact.
The first-party acosh entry checks `x < 1` before calling the unchanged upstream
routine: otherwise the 1.2.5 negative middle-range formula can cancel into a
finite positive logarithm argument rather than reporting the domain NaN.

Compile as C11 with normal IEEE floating-point semantics, `-fno-builtin`,
`-ffp-contract=off`, and without `-ffast-math`. QuickJS alone force-includes
`browser_js_math_redirect.h` to use the prefixed functions. The host regression
compiles this production adapter and compares its results to the host libm;
the production adapter itself has no host libm dependency.
