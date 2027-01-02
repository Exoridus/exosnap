# C++ conventions and coding standards

This is the contributor orientation for C++ layout, naming and approved coding standards. [Architecture overview](../architecture/overview.md) owns subsystem boundaries and constraints; this document owns where code and tests physically live and how it reads once you are there. [Build and test](build-and-test.md) owns running the build; [static analysis](static-analysis.md) owns the compiler/clang-tidy/cppcheck contract and which rules are automated.

## Coding standards

These decisions are the project default for first-party C++20. Apply them with judgement at native Windows boundaries and in hot paths; do not treat a linter warning as a reason to distort a contract. Automated enforcement is limited to checks with a clean baseline and positive canary; the rest are review criteria and advisory diagnostics.

### Approved practices (A01-A15)

- **A01 Braces:** Control-flow statement bodies use braces unless the whole statement is an obvious single-line guard already idiomatic in its file; do not add braces mechanically across untouched code.
- **A02 Explicit switch termination and fallthrough:** Every switch clause ends explicitly with `break`, `return`, `throw` or an intentional `[[fallthrough]]`; no accidental fallthrough.
- **A03 Meaningful initialization:** Initialize values and members before use with a meaningful value; value-initialize only where zero/empty is the domain meaning. Never rely on uninitialized storage.
- **A04 RAII:** Own resources through RAII objects across every exit path, including cancellation and failure teardown. Error handling must not bypass cleanup.
- **A05 Clear ownership:** Make ownership transfer explicit in interfaces and call sites; borrowed references must not outlive their owners, and callbacks/workers must retain what they access.
- **A06 Clear lifetimes:** Treat views, spans, references, iterators, captures and raw pointers as non-owning contracts with a stated lifetime; do not store a view of a temporary or destroyed owner.
- **A07 Validated lookups and optionals:** Check lookup results and optional values before dereferencing when the boundary or invariant does not already guarantee them. Prefer expressing a proven invariant in the type, a focused assertion or a boundary check, not a blanket null guard.
- **A08 Bounds-aware views:** Keep lengths and indices in their domain type; a span or view must carry a valid range and stay within its owner's lifetime. Validate sizes before indexing and avoid unbounded pointer arithmetic.
- **A09 Safe narrowing and arithmetic overflow:** Make narrowing explicit and checked; use checked helpers or preconditions for arithmetic that can overflow. Keep time, byte and sample units distinct.
- **A10 Typed casts:** Prefer `static_cast`, `std::bit_cast`, `std::memcpy` or typed views over C-style casts and `reinterpret_cast`; the C02 boundary rules below limit low-level casts.
- **A11 Synchronized shared mutable state:** Protect shared mutable state with the owning primitive and documented lock/atomic contract; atomics are for synchronization facts, not a substitute for ownership.
- **A12 Predicate waits:** Wait with a predicate or an explicit loop that handles spurious wakeups, timeout and cancellation; never assume one wake means the condition holds.
- **A13 Explicit error handling:** Propagate or translate failures at boundaries with the project's typed outcomes; empty catches and silently discarded failures need a documented cleanup/lifecycle reason.
- **A14 No hidden side effects:** Getters, comparisons, logging paths and hot-path observations do not mutate hidden state; state changes belong to explicit actions or commands.
- **A15 Exhaustive enum handling:** Switch over project enums exhaustively; compiler C4062 and `-Wswitch` remain blocking, and a `default` must not hide a new case.

### Rejected blanket practices (B01-B06)

- **B01 Single-exit functions:** Rejected. Early returns express guards and failure paths more clearly than nested state.
- **B02 Ban on dynamic memory:** Rejected. Dynamic allocation is required for variable-size media buffers, workers and Qt/FFmpeg/Win32 integration; ownership and bounds are the controls.
- **B03 Blanket ban on raw pointers, casts or native interop:** Rejected. Win32, COM, D3D11, NVENC and FFmpeg require native types and boundaries; document and validate them instead.
- **B04 Forced `break` instead of `return`:** Rejected. Structured returns are idiomatic and clearer than flag-and-break rewrites.
- **B05 Ban on exceptions:** Rejected. Exceptions are part of the C++ runtime and standard library contract; use them consistently at C++ boundaries and translate at native boundaries.
- **B06 Naming every literal:** Rejected. See C01: name domain values, not obvious zeros, ones, counters and identities.

### Project decisions (C01-C09)

- **C01 Constants:** Use meaningful named domain constants. Obvious `0`/`1`, loop counters, mathematical identities and small local sentinels remain literals.
- **C02 `reinterpret_cast` boundaries:** Restrict `reinterpret_cast` to verified, documented native interop or other necessary low-level boundaries. Validate size, alignment, type, lifetime and endianness as applicable. Prefer `std::bit_cast`, `std::memcpy` or typed views when appropriate. Never introduce unnecessary copies or allocations in hot paths.
- **C03 Semantic types and `auto`:** Use explicit semantic types where ownership, precision or units matter, including `std::chrono` units at boundaries. Allow `auto` for obvious return types, iterators, factories and redundant type spellings.
- **C04 `const` by default:** Make immutable locals and read-only API contracts `const` by default. Allow mutated counters/iterators, move-sensitive values and necessary generic code.
- **C05 Scoped enums:** Use scoped `enum class` for first-party types; preserve native ABI types where the platform or file format defines them.
- **C06 Aggregates and encapsulation:** Use public aggregate structs for simple values and DTOs; encapsulate state with invariants or behavior when it has rules. Do not add artificial getters/setters.
- **C07 Designated initializers:** Prefer C++20 designated initializers for aggregates with three or more meaningful fields and for easily confused parameters even with two. Permit obvious small value types and positional initialization where idiomatic; legacy positional code does not need mechanical churn.
- **C08 Cognitive complexity:** Prefer low cognitive/cyclomatic complexity over arbitrary line limits. Keep the existing cognitive complexity threshold 25 as a report/review gate and prevent unjustified new outliers; do not split functions or state machines solely to satisfy metrics.
- **C09 Domain boundaries:** Use strong domain types, chrono units and explicit ownership/contracts at module boundaries and future plugin APIs. Avoid gratuitous wrappers in proven internal hot paths; validate binary ABI and conversions where relevant.

### Enforcement boundaries

Compiler warnings remain strict: `cmake/exosnap_warnings.cmake` owns `/W4 /WX /sdl /utf-8 /w44062` and C4062 exhaustive-switch enforcement. `.clang-tidy` carries advisory checks and lists only globally qualified blocking checks in `WarningsAsErrors`; never use a blanket `WarningsAsErrors: *`. Local hooks run the quick changed-source preflight without configuring or building, IDE/local diagnostics stay advisory for unqualified checks, and PR CI runs the complete header-aware blocking pass plus the full test matrix. The single blocking rule metadata lives in `tools/exo-dev/src/lint/canaries.rs`. A rule is promoted only after a clean scoped baseline, a positive violation canary, stable tool identity and explicit ownership filtering; see [static analysis](static-analysis.md) for the candidate evaluation and current boundaries.

## Where things live

| Layer | Public headers | Implementation | Tests |
|---|---|---|---|
| Recording engine | `libs/engine/include/exosnap/engine/` | `libs/engine/src/` (platform code under `src/platform/windows/`) | `libs/engine/tests/test_*.cpp`, GoogleTest fixtures in `libs/engine/testutil/` |
| Other engine-adjacent libraries | `libs/<name>/include/` | `libs/<name>/src/` | `libs/<name>/tests/` |
| Qt/QML frontend, plain C++ view-models | `app/viewmodels/`, `app/models/` | same directory as the header (no separate `src/`) | `app/tests/` |
| Qt Quick adapters (`QObject`, exposed to QML) | `app/quick/ExoSnap/Quick/` | same directory | `app/quick/tests/test_*.cpp`, `app/tests/` |
| QML | `app/quick/ExoSnap/Quick/*.qml` | - | `app/quick/**/tests` (Qt Quick Test) |
| Updater (separate Qt Quick app) | `apps/updater/` | same directory | `apps/updater/tests/` |
| Rust developer/release tooling | `tools/<crate>/src/` | same directory | `#[cfg(test)]` modules next to the code; `tools/<crate>/tests/` for integration tests |

`libs/engine` is the recording/encode/mux/diagnostics core: no Qt, no
application policy. `app/` is the Qt Quick frontend and its C++ adapters; it
submits editable source rows and reads engine state, it does not reimplement
engine policy. `apps/updater` is a separate Qt Quick application, not a
second product frontend. Business/product policy stays in C++; QML owns
presentation, layout and interaction (see
[Product specification](../product-spec.md) for what counts as policy).

## Naming, per layer

**Engine (`libs/`)**: snake_case file names (`recorder_session.h`,
`capture_hub_policy.h`), namespace `exosnap::engine` (or a library-specific
sub-namespace). Types and enum values are PascalCase
(`class RecorderSession`, `enum class HubFrameKind { None, Held, Live }`).
Free functions and methods are PascalCase (`DeriveSegmentPath`,
`RecorderSession::Validate`). Members are snake_case with a trailing
underscore (`history_store_`). Constants are `kCamelCase`
(`kMinGainDb`, `kUnscopedRecordRequest`). Local variables and parameters are
snake_case (`gain_db`, `request_id`).

**Qt/App layer (`app/`, `apps/updater/`)**: PascalCase file names matching
the class they declare (`RecordViewModel.h`, `DeviceAdapter.h`), namespace
`exosnap`. Same PascalCase type/method convention as the engine. A `QObject`
exposed to QML additionally follows Qt's own convention for the members QML
reads directly: `Q_PROPERTY` names and their `READ`/`WRITE`/`NOTIFY`
accessors are camelCase (`Q_PROPERTY(bool scanning READ scanning NOTIFY
scanStateChanged FINAL)`), because QML property/signal-handler binding is
case-sensitive and camelCase is what QML expects. Prefer `FINAL` on a
`Q_PROPERTY` that no further subclass overrides.

**Rust (`tools/`)**: standard Rust naming (`snake_case` functions/modules,
`PascalCase` types), enforced by `cargo fmt` and `cargo clippy`, not by this
document.

Engine and app naming differ on purpose (snake_case vs. PascalCase file
names, engine's trailing-underscore members). Do not unify them; a
repository-wide rename for its own sake is out of scope for any change here.

## Includes and dependencies

Include order, enforced by `clang-format` (`SortIncludes`, see
`.clang-format`): the file's own header first (for a `.cpp`), then a blank
line, then third-party/system headers, then the project's own headers,
roughly nearest-namespace-last. Follow the order already in a file you are
editing rather than reordering it as a side effect of an unrelated change
(see [Formatting](build-and-test.md#developer-loop-tiers) on why formatting
and behavior changes stay in separate commits).

The engine does not include Qt headers. The app layer includes engine public
headers (`#include <exosnap/engine/recorder_session.h>`) and its own
`models/`/`capability/` headers with quotes for same-tree files. A forward
declaration is preferred over an include when only a pointer/reference is
used in the header (see `class RecordingHistoryStore;` forward-declared in
`RecordViewModel.h`, defined in its own header for `.cpp` files that need the
full type).

## Ownership and lifetime

- **RAII and value semantics** are the default: engine result types
  (`RecorderResult`, `SegmentPathResult`) are plain structs returned by
  value, not allocated.
- **Pimpl** hides platform/FFmpeg/COM state behind a stable public header:
  `RecorderSession` declares `struct Impl;` and a `std::unique_ptr<Impl>`
  member, copy is deleted, move is whatever the class needs.
- **COM/Win32 wrappers**: acquire in the constructor or an explicit
  `Open`/`Initialize` call, release in the destructor; do not leave a raw
  `HRESULT`-returning handle uninitialized across a fallible constructor.
  `CComPtr`/`wil::com_ptr`-style RAII wrappers are preferred over a bare
  interface pointer with manual `Release()`.
- **`QObject` parent ownership**: a `QObject`-derived adapter that is
  parented (`new DeviceAdapter(parent)`) is owned by that parent; do not also
  wrap it in `std::unique_ptr`. An adapter with no natural Qt parent owns
  itself via `std::unique_ptr` in its holder.
- **Borrowed pointers** (`RecorderResult* out_result`, `Type*` parameters
  without ownership transfer) are never null-unsafe by contract: the header
  comment states when null is accepted (see `Validate`'s `out_result may be
  null`) or asserts otherwise.

## Error and result conventions

At a Win32 boundary, an engine result carries a signed 32-bit `HRESULT` plus
a phase enum and a free-text detail (`RecorderResult`: `error_code`,
`error_phase`, `error_detail`). At an FFmpeg boundary, negative return codes
map to the same shape rather than being propagated as raw `int`. A
filesystem/std-library boundary uses `std::error_code`
(`SegmentPathResult::error`); this codebase does not use `std::expected`
(the project targets C++20; `<expected>` needs C++23 even on the exact MSVC
toolset this repo builds with). Prefer a small domain-specific result struct
with a named `Ok`/`Fail` factory pair over throwing across a Win32/FFmpeg/Qt
boundary. A `bool` return plus an optional out-parameter
(`bool Validate(const RecorderConfig&, RecorderResult* out_result)`) is used
where the caller usually only needs the yes/no and opts into detail.

## Threading and state machines

State that changes with the recording lifecycle (record/pause/stop, capture
hub leases, edit-session playback) is modeled as an explicit enum-driven
state machine (see `UiRecordingState` in `RecordViewModel.h`,
`CaptureHubState`/`StepCaptureHub` in `capture_hub_policy.h`) rather than a
scatter of booleans. A "step" function that computes the next state and the
actions to perform from the current state and an event is preferred over
inlining the transition logic at each call site: it makes the transition a
single reviewable/testable unit (see the comment on `StepCaptureHub` in
`capture_hub_policy.h` for why this matters for a strict Win32 invariant).
Cross-thread handoff uses the project's existing worker/queue primitives
(see `libs/engine/src/` for the capture/encode thread implementations); do
not add a new synchronization primitive type without checking whether an
existing one already covers the case.

## Comments

Explain non-obvious correctness, safety, ownership/ordering, or a
compatibility workaround - not what a line visibly does. A comment that
states a measured, verified fact (see the `<expected>`/MSVC example above,
or the DXGI single-duplication-per-process comment in
`capture_hub_policy.h`) is worth more than a restated invariant. No task/PR/
commit/session references in source comments; see
[AGENTS.md](../../AGENTS.md) for the full rule.

## Adding a target, a test and running it

1. A new engine source file goes in `libs/engine/src/` (or the matching
   `libs/<name>/src/` for another library); its public header, if any, goes
   in the matching `include/exosnap/<name>/` directory. Register new source
   files in the library's `CMakeLists.txt`.
2. A new engine test is `libs/engine/tests/test_<subject>.cpp`, registered as
   a GoogleTest binary in `libs/engine/CMakeLists.txt` next to its
   neighbors. Run it narrowly while iterating:
   ```powershell
   cargo exo-dev test --filter test_<subject>
   ```
3. A new Qt Quick adapter goes in `app/quick/ExoSnap/Quick/`, registered in
   the QML module's `CMakeLists.txt`; its QML consumer lives beside the
   other `app/quick/ExoSnap/Quick/*.qml` files. Its C++ test is
   `app/quick/tests/test_<subject>.cpp`; QML-level behavior is covered by Qt
   Quick Test under `app/quick/`. Both run through the test target
   `ci-build-debug` builds (see [Build and test](build-and-test.md)).
4. A new `exo-dev`/`exo-verify`/`exo-guest` Rust subcommand goes in the
   matching crate under `tools/<crate>/src/`, with its own `#[cfg(test)]`
   module. Run it narrowly:
   ```powershell
   cd tools
   cargo test -p exo-dev <test_name_substring>
   ```

Run the full local gate once before pushing; the pre-push hook already does
this (see [Build and test](build-and-test.md#developer-loop-tiers)).
