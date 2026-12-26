# Replaying the 0.21.0 dyn baseline

Run from the root of this test revision with Python 3.10+, CMake, LLVM/LLD
20 and `nm`. The reference compiler and library come from
`0536674aff944a5334c84f1326034f6ed0ba0fc2`. This is an opt-in historical
comparison. A match includes known defects. Keep it out of the default
pass/fail suite so later fixes can have their own positive controls.

```sh
cmake -S . -B build
cmake --build build
export TOKA_LIB="$PWD/lib"
python3 tools/scripts/test_dyn_trait_baseline_0210.py \
  --build-dir build --output-receipt build/dyn-0210.json
ctest --test-dir build --output-on-failure \
  -R '^toka_(permission_syntax|typesyntax_canonicalization|pal_borrow_receipt|stage1_dynamic_trait_parameter_cede|signature_driven_cede_remaining_routes|dyn_fn_binding_lifecycle)$'
python3 tools/scripts/test_g1_lifecycle.py --build-dir build
bash tools/scripts/test_g1_sourceless_replay.sh
python3 tools/scripts/test_018_stage1_verification.py --build-dir build \
  --output-receipt build/static-async.json
bash tools/scripts/test_tki_cache_validation.sh
```

The local receipt includes the checkout, runner and compiler digests, host,
compiler version, exact commands, exit codes, stdout and stderr. For semantic
checks, decode each command's stdout as diagnostics JSON for zero-based ranges,
warnings and related locations. Rejected programs also run through `-c` and
`--emit-llvm` with no object, interface or IR left behind. The generated B2
inputs are stored verbatim. Keep receipts local since paths and symbols can
identify the build directory.

## Reference observations on macOS ARM64

| Probe | 0.21.0 result | Regression use |
| --- | --- | --- |
| B1-complete / B1-missing | The existing full spelling reports E0463 for `Item=i32` and E0617. Omitting the binding reports only E0617. | Split the candidate positive from the missing-binding rejection. |
| B1-call / bound-return | The real call also gets a second E0617 and E04571. The separate return gets E0463 and E0617. | The call checks for 23 if admitted. A signature error alone cannot establish the return restriction. |
| B2 | See below. | Compare receiver authority against a concrete call. |
| B3-receiver / B3-argument | Both check. Only the ordinary consuming argument runs, with result 15. | Record the declaration-only acceptance separately. It says nothing about cleanup. |
| rollback | E04509 once at `amount` in `forward(cede source).take(amount)`. No E0438 or E0410. A subsequent use of `rejected` produces E0402. | Keep the ordinary dyn return reachable and verify the failed call restores its sources. |
| Other negative controls | E0617 for unbound aliases and fields, generic traits and methods, async and Self results. E0437 for private methods. E01245 for multiple facets. | Preserve the existing failure sites and reasons. |
| Ordinary execution | `g06_dyn_trait_proposal`, `g08_empty_marker_dyn_vtable` and `g08_trusted_generic_dyn_vtable` exit 0 at both levels. | Keep concrete dispatch, empty traits and generic implementations working. |

All B2 methods declare `read(self#)`. Each cell uses a separate function body.

| Parameter | `r.read()` | `r#.read()` |
| --- | --- | --- |
| `r#: Reader` | E0443 | accepted |
| `r: dyn @Read` | accepted | accepted |
| `r#: dyn @Read` | E0417 | E0417 |

## Link and run controls

Each cell has a fresh working directory, no inherited Toka paths or build
cache, and the same checkout library. Source builds see only the provider
source in the import directory. For interface builds the runner deletes the
temporary provider source before compiling the consumer, checks the recorded
source path is gone, and exposes only `provider.tki` and `provider.o`.
The receipt retains TKI metadata, hashes and both object symbol listings.

| Probe | Source -O0 | Source -O2 | TKI + object -O0 | TKI + object -O2 |
| --- | --- | --- | --- | --- |
| B4 · existing visibility pair, import renamed to `provider` | 12 | 12 | 12 | undefined VisibleShape vtable |
| B5 · `Sample<u8>` instantiated in the consumer | 15 | 15 | 15 | 15 |

Numbers are the checked method results. The executables exit 0 on success.
B4 at -O0 has a consumer reference and matching provider definition.
At -O2 the provider loses the definition. Only the matching unresolved symbol
with no executable counts as the observed failure on macOS ARM64. Other hosts
get no expected failure exemption. B5 can optimize away the table entirely.

The broader `tests/pass/g08_comprehensive.tk` also prints the expected
`ID is: 1` at both levels on this host. Its -O2 run later aborts at
`Custom hex mismatch`, reproducible with `obj: Entity` in place of
`obj: dyn @Identity`. Keep that separate failure visible in wider regression runs.
