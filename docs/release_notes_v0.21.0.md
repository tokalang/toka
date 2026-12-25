# Toka 0.21.0 Release Notes

Toka `0.21.0` orthogonalizes colon type ascription (`:`), local/expression type inference, and explicit `as` conversions across the language (`language_epoch: 0.21`), closes anonymous-record & closure layout safety boundaries, and enforces three-layer `.tki` interface replay isolation (`compiler_version: 0.21.0-1`, `checked-local-v2`).

## Key Changes

### 1. Orthogonal Colon Ascription (`:`), Inference, and `as` (`E0497`)
- **Single-Role Type Ascription**: `:` is strictly restricted to untyped source-written literals (numeric, `null`, `uninit`, `todo`, `() : ()`), literal unary prefixes (`-`, `~` without handle modifiers), and untyped placeholders/aggregates (`[..] : [T; N]`, `(f = ..) : (f: T)`). Writing `: T` on an already-typed variable, binding, call, or expression now fails with `error[E0497]`.
- **Fold-Safe Classification**: AST folding persists `SourceOperandIsAscribable` before constant folding so `("a" == "a"):bool`, comptime builtins, and const-generic parameters cannot bypass `E0497`.
- **Precedence & `E01266` Guidance**: Pre-existing errors on the target type or left operand (`E0625`, `E0492`, `E0496`) suppress cascading `E0497`; `E01266` guides authors toward inference (`auto x = expr`), `lit:T`, or `expr as T`.

### 2. Anonymous Record & Closure Soundness
- **Whitelist & Write Monotonicity**: `preservesIndirectionWriteMonotonicity` enforces read-only-to-writable monotonicity across indirections (`&ro -> &i32#` rejected with `E04606`), pointee base-type invariance (`&i8# -> &i64#`, `*i8# -> *i64#`, `*i8 -> ?i64` rejected), inner raw-pointer nullability invariance (`R-3`), scalar widening-only coercions (`i32 -> u8`, `i32 -> u64`, `f64 -> f32` rejected), closure capture boundaries (capturing closures cannot degrade into thin `fn(...)` fields), and forbids array-to-pointer or reference-to-value representation decay inside typed anonymous records.
- **Nominal & Unit Boundaries**: `() : ()` unifies cleanly to `Unit`; anonymous records cannot be ascribed to nominal `ShapeType`s via `:` (`E04606`).
- **Fail-Closed Lowering**: `CodeGen::genAnonymousRecordExpr` binds capture-free thin `fn(...)` fields to the permanent global `__toka_empty_fn_environment`, restricts scalar conversions to lossless `SExt`/`ZExt`/`FPExt`, and rejects any remaining LLVM physical type mismatch before `CreateStore`.

### 3. Global Initializer, Default Value & Generic Async Checking
- **Global & Default Coverage**: Non-interface module `M.Globals` initializers (including `const` declarations) and untriggered non-generic `ShapeMember`/`FunctionDecl::Arg` default values are checked consistently in `Sema::checkModule`, alongside `genConstant(CastExpr)` / `genGlobal` support for top-level `() : ()` and anonymous record constants.
- **Generic `async` `.await` Contract**: `Sema_GenericValue` wraps generic `EffectKind::Async` calls in `core/task::TaskHandle<...>` so `async` helpers forwarding hatted handle types resolve cleanly on `.await`.

### 4. Three-Layer `.tki` Interface Isolation (`0.21.0-1`)
- **Replay Surface & Local Body Policy**: Bumps `TOKA_COMPILER_INTERFACE_VERSION` to `"0.21.0-1"` and `TOKA_DEFAULT_LANGUAGE_EPOCH` to `"0.21"` (`format_version: 7`, `encap_epoch: 0.19`), binds `checked-local-v2` into `replay_surface_hash`, validates `local_body_policy` / `local_body_definitions`, and preserves source-less `Outcome` contract body recheck exemption.

## Release & Platform Policy
- **Core Blocking Platforms (Tier 1)**: `linux-x64`, `linux-arm64`, and `macos-arm64`.
- **Continuous Dogfood Target (Tier 2)**: `windows-x64` (MSYS2 / MinGW-w64 Clang SDK path).
- **Qualification Contract**: Conforms to `toka.release-platforms.0.21.v1` with 66 installed SDK candidate control receipts (`test_0_21_candidate.py`), `test_colon_ascription_0210.py` (`90/90`), full conformance (`325/325`), and full CTest verification (`145/145`).
