# Toka 0.21.0 Compatibility Notes, Migration Guide & SDK Acceptance Checklist

## 1. Release Positioning & Breaking Contract Overview

- **Breaking Colon Ascription Orthogonalization (`0.20` -> `0.21` Language Epoch)**:
  - Toka `0.21.0` sets `TOKA_DEFAULT_LANGUAGE_EPOCH = "0.21"`, updates `TOKA_COMPILER_INTERFACE_VERSION` to `"0.21.0-1"` (`TOKA_INTERFACE_FORMAT_VERSION = "7"`, `TOKA_DEFAULT_ENCAP_EPOCH = "0.19"`), and adds `local_body_policy: checked-local-v2` into `replay_surface_hash`.
  - Colon ascription `:` is restricted strictly to untyped source operands (numeric/string/bool literals, `-lit`/`~int`, `null`, `uninit`, `todo`, `()`, untyped closures, and untyped `[...]` / `(f = ...)` aggregates). Applying `: T` to any variable, binding, call result, field projection, `unsafe` block expression, or already-typed expression is rejected with `error[E0497]`.
  - All value conversions (integer widening/narrowing, float casts, `Addr`/`OAddr` conversions, `*T` <-> `?T`, `*T` -> `*void`) must use explicit `as T`.
  - Anonymous record ascriptions `(f = expr) : (f: T)` enforce read-only/writable monotonicity, pointee base-type invariance behind indirection, lossless scalar widening only, capture-free thin `fn(...)` safety (capturing closures must use `dyn fn(...)`), and cannot target nominal `ShapeType`s.
  - Module top-level `auto`/`const` globals and untriggered non-generic `shape`/`fn` default values are now eagerly checked in `Sema::checkModule`.
- **No `1.0` Stability or Cross-Version ABI Claim**:
  - Toka `0.21.0` is an iterative pre-1.0 development release on the `0.2x` line and does not provide cross-version binary (`.o`) or interface (`.tki`) compatibility with `0.20.x` or earlier releases.

---

## 2. Source Migration Guide (`0.20.x` -> `0.21.0`)

### 2.1 Replacing Typed `expr:T` with Inference or `as T`

```toka
// BEFORE (0.20.x)
auto copied = value:i32
auto widened = byte_val:usize
auto p_opt = *node:?Node
auto raw_idx = field.offset:usize

// AFTER (0.21.0)
auto copied = value             // type inference on already-typed binding
auto widened = byte_val as usize // explicit conversion uses `as`
auto p_opt = *node as ?Node     // raw pointer widening uses `as`
auto raw_idx = field.offset     // comptime/const-generic expressions are already typed
```

### 2.2 Literals, Placeholders & Aggregates Keep `:`

```toka
auto port = 8080:u16
auto ?ptr = null:?i32
auto slot = uninit:i32
auto unit = () : ()
auto cb = { [cede item] => item.id }:dyn fn() -> i32
auto rec = (id = 1, flag = true) : (id: u64, flag: bool)
```

---

## 3. Diagnostic & Safety Reference

| Rule / Boundary | Surface Example | Outcome & Diagnostic |
| :--- | :--- | :--- |
| **Colon Ascription on Typed Expr** | `x:i32`, `(1 + 2):i32`, `(&v):&i32`, `(0:usize):usize` | Rejected with `error[E0497]` (omit `:T` for inference, or use `as T`) |
| **Inline Type Annotation on `auto`** | `auto x: i32 = val` | Rejected with `error[E01266]` (guiding inference / `lit:T` / `expr as T`) |
| **R-3 Inner Nullability Invariance** | `*?*i32` / `**i32 as *?i32` | Rejected with `error[E04606]` |
| **Anon Record Permission / Width / Lossy Cast** | `(r=&ro):(r:&i32#)`, `(r=&i8_v):(r:&i64)`, `(x=big_i32):(x:u8)` | Rejected with `error[E04606]` |
| **Anon Record Thin `fn` Capture / Array Decay** | `(cb={[cede y]=>y}):(cb:fn()->i32)`, `(p=arr):(p:*i32)` | Rejected with `error[E04606]` (use `dyn fn(...)` / explicit pointer op) |
| **Global Non-Null Raw `null`** | `auto *P = null:*i32` at module scope | Rejected with `error[E0483]` |
| **Stale / Unregistered `.tki` Replay** | pre-`0.21` epoch/hash or omitted `local_body_definitions` | Rejected with `error[E0901]` |
