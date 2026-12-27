# Public semantic evidence v2

Use `tokac --semantic-evidence=v2 --check-only main.tk` or
`toka evidence --version 2 --json main.tk`. The unversioned SDK command,
`--semantic-evidence=json` and its legacy alias still emit [v1](semantic_evidence_v1.md).
Consumers select the version explicitly and reject unknown versions.

The [compiler schema](../schemas/toka.semantic-evidence.v2.schema.json) and
[scoped SDK schema](../schemas/toka.semantic-evidence-view.v2.schema.json)
retain the previous decision fields. Rule `DYN-DISPATCH-001` adds a structured
`dyn` object. The SDK uses separate v2 decision and reason identifiers.

| Operation | Static facts |
| --- | --- |
| `DynFormation` | Trait declaration identity, ordered schema, exact binding types and their original name and type positions |
| `DynErasure` | Borrow permission and source path. An accepted concrete conversion also identifies the owner and each slot's selected symbol and default status |
| `DynForward` | The existing view's source and requested borrow, without an inferred implementation |
| `DynCall` | Declared method, zero-based slot, receiver source and permission, argument types and transfers, substituted result and return dependencies |

A rejected decision carries the diagnostic code and primary location. The
origin of a method is its trait declaration. Only a concrete erasure can
name a static implementation. A call through the borrowed pair may reach
different implementations at runtime.

Source and interface declarations have different physical locations. Compare
caller-side decisions by their canonical identities and semantic fields.
Use positions from the actual file being inspected. Formatting may move
bindings without changing the schema. Enabling evidence leaves generated
object and interface bytes unchanged.
