# Migrating to Oby 0.9

Ownership is now a compile-time binding and storage contract. See [memory](memory.md)
for the full rules. Images use format 16; rebuild older bundles with this compiler.

- Replace `object::manual(value)` with deliberate `malloc<T>()` allocation.
  Replace `object::free(value)` with `free(value)`.
- Mark ownership-taking parameters `move T name`. Calls retain ordinary syntax.
- Return aliases as `ref<T>`; owning `T` results must come from an owning binding,
  fresh allocation or extraction. Ordinary parameters cannot silently return ownership.
- Extract owned fields/elements with `move parent.child` or `move array[index]`.
  Use `move global` for a global handoff. Plain reads are reference views.
- Default heap captures reference their source. Add `[move state]` between the
  parameter list and result arrow when a closure must own captured state.
- Reassignment immediately destroys the old owned local. Keep references valid.
- Free only a manual allocation or the actual owning binding. Freeing an arbitrary
  alias cannot cancel the original owner's cleanup.
- Collection copying of heap elements requires an explicit copier. Store shared
  references in `ref<T>` containers. Immutable program constants remain shared.
- Preserve concrete ownership types at native/type-erased boundaries. Host-held
  manual data needs its destruction schema; callable values also need program code.

The runtime no longer repairs alias ownership, detects owning cycles, or maintains
scope/child ownership lists. These are programmer responsibilities. Conditional
binding transfers still receive generated cleanup flags, and VM errors unwind
compiler-described live roots.
