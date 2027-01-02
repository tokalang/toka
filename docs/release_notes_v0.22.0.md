# Toka 0.22.0 release notes

## Synchronous borrowed dispatch

Use `dyn @Read<Item = i32>` as an in-place parameter. Supply every associated
type exactly once. Bindings are matched by declaration and exact type identity.
Transparent aliases and generic substitutions are supported. Method order
comes from the trait. An explicit override occupies the default's slot.

A shared receiver cannot call `self#`. A writable receiver also needs an
explicit `#` on the call. A consuming receiver makes a trait ineligible.
These corrections apply to existing ordinary dyn code. A method can still
consume an ordinary argument. Bound views cannot be returned, stored or
captured. Dynamic async, owning trait objects, generic traits and `per type`
dispatch remain outside this version.

## Rebuilding and inspecting a dependency

Rebuild providers and consumers together. The compiler interface is
`0.22.0-1` and the language epoch is `0.22`. The encapsulation epoch stays
`0.19`, the interface format stays 7 and executable bodies retain
`checked-local-v2`. A default instantiated in a consumer requires its
checked dependencies.

The following paths are relative to the repository or extracted SDK root.

* `docs/compatibility_0.22.md` explains migration and default body replay.
* `examples/dyn_dispatch/README.md` shows how to run the example with source
  or with just the provider interface and object.
* `docs/semantic_evidence_v2.md` describes the binding, receiver, slots and
  transfers reported by `toka evidence --version 2 --json main.tk` in the
  example directory. The default v1 output is unchanged.

## Qualification targets

The required archive targets are Linux x64, Linux ARM64 and macOS ARM64.
Intel macOS requires separate optional evidence. Windows x64 continues
through the MSYS2 source-build and COFF checks. It is not an archive target.
