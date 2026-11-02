# Canonicalization fixture corpus (decision #19f)

Paired files consumed by `tests/json/test_canonical_fixtures.cpp`:

- `NN_name.json` — a captured request body (must be a valid JSON object).
- `NN_name.expected` — the canonical text per llmp-spec §6.1, **one logical
  line**, with escapes: `\xHH` for byte HH, `\\` for a literal backslash;
  a single trailing newline is stripped. Everything else is literal bytes.

The `.expected` text must be **hand-derived from §6.1 rules or reviewed
line-by-line** — never dumped out of the implementation (goldens precede and
judge code).

Provenance: anonymized real OpenCode request bodies (strip account ids,
file paths outside the workspace, secrets). Capture started day one per
decision #19f; every conversation shape seen in production earns a seed pair,
especially shapes that broke affinity.

Loader resolution: env `LLMP_FIXTURE_DIR`, else the nearest ancestor of the
test's CWD containing `tests/fixtures/canonical`. Empty dir ⇒ test passes
with a "no fixtures yet" note.
