# Qualifying the 0.22 SDK

## Before a release candidate is frozen

Build the test-enabled compiler in Release mode and run the complete CTest
and compiler suites. Use the same target and a separate build directory with
`BUILD_TESTING=OFF` for standard SDK checks. Keep the two sets of binaries
separate. A PR run can report behavior on the tested host and CI runners.
It cannot establish that an eventual release archive contains the same bytes.

From a clean source checkout, run the focused controls below. The previous
compiler path points to a separate 0.21 build with its matching library.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON
cmake --build build --parallel 4
python3 tools/scripts/test_pass.py --prepare-runtime-only
ctest --test-dir build --output-on-failure
python3 tools/scripts/test_dyn_trait_semantics.py --build-dir build --all-modes --output-receipt build/dyn-modes.json
python3 tools/scripts/test_dyn_trait_codegen.py --build-dir build --output-receipt build/dyn-codegen.json
python3 tools/scripts/test_dyn_trait_replay.py --build-dir build --previous-tokac /path/to/0.21/build/bin/tokac --output-receipt build/dyn-replay.json
python3 tools/scripts/test_0_22_release_contract.py
python3 tools/scripts/test_release_workflow.py
```

Check the primary range on negative binding and rollback examples. In the
large-record example compare direct and indirect `sret`, then confirm both
normal and early returns drop the original exactly once. For separate linking,
retain the provider object and interface and remove its source before compiling
the consumer. Inspect the declaration slots at `-O0` and execute both `-O0`
and `-O2`. Optimizers may remove a table entirely.

## Required evidence for an immutable candidate

1. After review and merge, select the exact clean 40-character revision.
   Reconfigure from scratch. Confirm the same revision in the generated
   version header and SDK descriptor and check all four tool versions.
2. Run the complete release gate for Linux x64, Linux ARM64 and macOS ARM64.
   Preserve test, conformance, diagnostic, replay, cache, tooling, incremental,
   native build, QSLite, async, sanitizer and package results. In particular,
   the native build reference requires 100 cycles. Keep the TaskHandle and
   restricted cancellation reports for this same revision.
3. Build the standard SDK independently on each required runner. Verify its
   archive and installed tools, including the example, TKI metadata, missing
   material controls, formatting, evidence v2, visibility and compositional
   convergence. The installed control verifies its script and fixture digests.
   Windows x64 exercises COFF through the separate MSYS2 job. Include Intel
   macOS only with its own successful evidence.
4. Validate the platform summary with the original workflow run ID and attempt.
   Each required row must contain the matching `candidate_022` proof.
   Independently replay the exact candidate archives in a clean environment
   without compiler sources. Match target, revision, archive hashes and all
   four installed tool hashes. Preserve logs, receipts, archive IDs and digests.
5. Stop on any missing or mismatched input. A revision or binary change
   requires new qualification and replay. Tagging, draft creation, asset
   upload and promotion remain separate authorized actions. Later gates
   recheck the annotated tag, candidate binding, checksums, draft assets
   and replay identity before publication.

A local command plan can be inspected with
`python3 tools/scripts/prequalify_release.py --revision HEAD --version v0.22.0 --target native --dry-run`.
It neither runs nor replaces the required candidate checks.
