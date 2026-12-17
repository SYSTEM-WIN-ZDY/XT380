# QuickJS browser integration

Upstream: https://bellard.org/quickjs/quickjs-2026-06-04.tar.xz
Version: 2026-06-04
Archive SHA-256: b376e839b322978313d929fd20663b11ba58b75df5a46c126dd19ea2fa70ad2a

Only the MIT-licensed engine, regular expression, Unicode and dtoa core is linked.
The libc, shell, compiler, filesystem, process and OS module-loader bindings are
not imported. The core adds CONFIG_XJ380_SINGLE_THREAD guards to disable OS
Atomics/pthreads and malloc_usable_size; browser allocation accounting uses
a private size header with JS_NewRuntime2. Stack and interrupt checks remain enabled. Browser host bindings live in
user/browser/browser_js.cpp. Runtime memory, stack and evaluation work are bounded.

`build_backtrace` pins its error object while formatting and releases it on every
exit. Callers can pass a borrowed `rt->current_exception`; an allocation failure
can replace that exception during formatting. The pin prevents a use after free,
and failed string construction exits without passing `JS_EXCEPTION` as a property
value. The buffer is also released on filename/property failures.

The browser embeds URL-based ES modules without performing network work inside
the engine loader. These additive hooks preserve the original default paths:

- `JS_EVAL_FLAG_DEFER_MODULE_RESOLVE` is valid only with module compile-only
  evaluation. It parses unchanged JavaScript into a module while deferring the
  existing dependency resolver until the embedding has fetched the graph.
- `JS_GetModuleRequestCount/Name/Attributes` expose parser-discovered static
  imports and re-exports. Names and attribute values are owned copies; callers
  release them with the ordinary atom/value APIs.
- `JS_InstantiateModule` runs the existing resolver, function creation and linker
  without executing module code. It does not globally prune unrelated pending
  graphs on failure. `JS_IsModuleInstantiated` is a readonly status query used to
  retain valid shared dependencies while rejecting a failed, partially linked
  graph. The original `JS_ResolveModule` and `JS_EvalFunction` paths are unchanged.
- An optional `JS_SetHostImportModuleFunc` receives the already converted
  `import()` specifier and native Promise resolvers. The embedding retains those
  resolvers while it queues asynchronous fetches, then uses the original module
  evaluator and namespace API. Without this callback, upstream dynamic-import
  behavior is unchanged. No import syntax or source text is rewritten.

The first-party runtime keeps module identity by requested HTTP(S) URL and uses
the final response URL as the dependency base and `import.meta.url`. It supports
cycles, live bindings, singleton evaluation, dynamic imports, preloading without
evaluation and native top-level-await promises. Source/graph/work/heap limits
remain bounded. Bare-specifier import maps, non-JavaScript module types and
import attributes are unsupported. Fetch policy, MIME validation, same-origin
restrictions and HTML script lifecycle remain the application host's
responsibility. Replacing a document destroys its module cache and pending
resolvers; stale response tokens are ignored. A bounded rejection tracker reports
unhandled native promises at completed microtask checkpoints, without replacing
Promise or relying on page-modifiable Promise methods.
