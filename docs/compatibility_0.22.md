# 0.22 compiler interface compatibility

The compiler interface is `0.22.0-1`. Its language epoch is `0.22` and the
encapsulation epoch stays at `0.19`. Rebuild all 0.21 interfaces and dependency
objects together. A 0.21 and a 0.22 compiler reject one another's interface
when the source is unavailable. With source, stale artifacts cause a source
fallback. These interface identifiers are independent of release labeling.

## Borrowed dispatch

A trait with associated types needs complete explicit bindings at each dyn use.
A writable receiver requires both declared authority and an explicit `#` on
the method call. A consuming receiver makes the trait ineligible. Code relying
on implicit upgrades of ordinary dyn receivers must be updated. The borrowed
pair adds no ownership or cleanup slot. A binding cannot be used to bypass
normal access checks.

## Replay representation

Format 7 already stores imports, constraints, ordered method signatures and
bodies in Toka syntax. It also has a comma-separated local definition list.
The compiler now identifies a retained trait default with `t/I/J`, where
`I` indexes the trait and `J` its method, both zero-based. The existing `f/I`
and `i/I/J` entries identify functions and explicit impl methods. A specialized
copy of a default is derived and omitted from the explicit method list.
No new physical section or binary layout is required. The compiler and
language checks protect older readers from the new semantics.

The policy remains `checked-local-v2`. A default uses the same deferred
checking as an executable template. Its declaration owns the body and its
lexical dependencies. A concrete impl supplies `Self` and the associated
items. An explicit method wins without requiring the default to be selected.
The reader checks the local definition list against the parsed bodies and
rejects missing, duplicate or unregistered material. An edited body or
signature changes the replay surface hash. The build plan also checks resolver
coordinates, selected dependencies, epochs and the generated interface digest.

A helper called through an import alias follows the same dependency rules.
A signature and a linkable object alone cannot qualify a helper needed by a
consumer-instantiated default. The consumer must be able to recheck its
retained body. Missing material is rejected with E0406. An imported generic
helper whose checked template is available can be specialized locally.

## Reproduction

The [installed SDK example](../examples/dyn_dispatch/README.md) shows how
to remove a provider source file and replay a checked interface with its object.

The source checkout's `tests/semantics/dyn_replay` suite includes a re-export,
an external package, a caller with a same-named helper, a generic owner and
a concrete override. Run the following in a source checkout. The optional
previous compiler is a separate 0.21 source build with its matching library.

```sh
python3 tools/scripts/test_dyn_trait_replay.py --build-dir build-verify \
  --previous-tokac /path/to/0.21/build/bin/tokac \
  --output-receipt build-verify/replay.json
```

For machine-readable decisions see [semantic evidence v2](semantic_evidence_v2.md).
