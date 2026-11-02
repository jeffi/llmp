# Component Doctrine — dual-variant compatibility rules

Distilled from the threaded-vs-poll spec comparison, the repair batch, and the
fresh-eyes re-audit (see `../llmp-poll/comparison.md`, `re-audit.md`). Every
module agent inherits this alongside its module contract; "Violations fail
review" applies to this file exactly as it does to the §10 dependency graph.

## Principles

1. **Policy is math; mechanism is injected.** A component's spec must be
   statable without describing how it waits, sleeps, or threads. If waiting
   appears in a spec section, that section belongs to an adapter, not the
   kernel. Runtime dependencies arrive as parameters: clock (`TimePoint now`),
   sinks (`StatusSink*`, `EvictSink`, `ResolutionSink`), completions
   (`AdmitFn`).

2. **Continuation-first APIs; blocking is a wrapper, never the kernel.**
   Blocking code wraps a callback kernel in one line (`acquire()` over
   `try_acquire()` + L8 wait); the reverse is impossible. Any API that could
   wait returns `immediate-result | handle + completion`; the blocking
   convenience lives in a separately-compilable TU (`router_wait.cpp` is the
   canonical example — the poll build links without it).

3. **Completion callbacks never run under a lock.** AdmitFn fires after L3 is
   released; same law for any callback a kernel invokes. Lock-scoped callback
   contracts are a permanent portability tax (and a deadlock inventory
   liability — llmp-spec §4.4).

4. **No wall clock, no self-chosen execution context.** Components take
   injected time (fake-clock tests must be able to pin exact deadlines) and
   deliver outcomes through the injected sink (`nullptr` = inline = threaded
   law; poll injects `reactor.post`). Nothing calls `std::chrono::*::now()`
   or spawns threads except `app` wiring and the pinned thread inventory.

5. **Byte-understanding is separated from byte-transport.** Codecs, parsers,
   and serializers are pure byte-span functions in standalone headers
   (`http/framing.hpp` is the model: no sockets, compile-and-test alone).
   Socket strategy is variant-owned; the codec is manifest-shared.

6. **Cross-variant contracts are pinned lists, not prose.** The `/stats`
   field list (§5.3), the `EvAlert` code enum (§5.4), JSONL key sets, and
   canonicalization separators (§6.1) are exact-field goldens with
   byte-compare tests. A new field/code requires amending the pinned list in
   the same change — never "see prose".

7. **Every reuse claim names its tier, stated at tier strength.**
   - **T1 byte-shared** — manifest files (00-infra §1.1), kept identical by
     `shared-sync` discipline;
   - **T2 kernel-shared + adapters** — one kernel source, per-variant glue
     compiled in/out (core minus `router_wait.cpp`);
   - **T3 behavioral contract** — scenario/integration suites and mockllama:
     same observable behavior against either binary, NOT identical source.
   Claims stronger than the tier's truth are review violations (this exact
   failure burned the poll spec's first draft).

8. **The seam manifest is exhaustive.** Every source file is either
   manifest-shared (T1/T2) or variant-owned; no third category, no "shared
   by vibes". New files answer the question in their module PR.

9. **The two-implementation gate.** Before freezing any module API, answer:
   *what breaks if this must run single-threaded?* and *what breaks if
   blocking is banned?* The answers name the seams this doctrine wants. (The
   full thought experiment — authoring the poll spec — found the 600 s poller
   wedge, the GET-less `Client`, and unrepresentable policy-reject; the
   two-question gate is the cheap everyday version.)

10. **Enumerate outcomes before legislating when they fire.** The at-enqueue
    Reject law (§7.2) briefly made `--bound-full-policy reject`
    unimplementable because the enum lacked `BoundFull`. New rules about *when*
    something happens must map onto the frozen outcome type, or the type is
    amended first.

## Component classification (v1)

| component | tier | note |
|---|---|---|
| `json` (parser, DOM, canonical_prompt) | T1 | pure; golden-vectors pinned |
| `util` (log, options, hash, rsrc) | T1 (superset-only in poll) | |
| `http/framing.hpp`, `message.hpp`, `SseObserver` | T1 | byte-span pure, standalone |
| `status` `events.hpp` + goldens + `/stats` list | T1 | additive-only enum contract |
| `core` kernel (registry, digest, affinity, tickets, health SM) | T2 | `router_wait.cpp` threaded-only; `ResolutionSink` injected |
| `http` Server/Client | variant-owned | threaded: threads+blocking; poll: reactor SMs; same `Client` API shape where sensible |
| `llamacpp` adapters | variant-owned | async ops in poll; shared control-plane semantics (GET surface, `--probe-timeout`) |
| `proxy` pipeline | variant-owned | threaded: sequential per-request; poll: 13-state SM table; SHARED step-order + error-translation rules (§5.5) |
| `app`, integration suite, mockllama | variant-owned | mockllama/integration = T3 behavioral contract |
