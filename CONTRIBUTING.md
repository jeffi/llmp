# Contributing

## Versioning & release convention

The one rule: **release tags carry three numbers, version-line branches carry
two.** That asymmetry is the whole trick — a branch can never share a name with
a tag, so `git checkout v0.2` always means a line and `git checkout v0.2.0`
always means a release.

| Kind              | Name form | Example           | Meaning                                         |
| ----------------- | --------- | ----------------- | ----------------------------------------------- |
| **Release tag**   | `vX.Y.Z`  | `v0.2.0`, `v0.2.1`| An exact shipped commit; annotated. Reserved to tags. |
| **Version-line branch** | `vX.Y` | `v0.2`, `v1.0`   | The long-lived line where features land and bugs are fixed. |
| **Trunk**         | `main`    | `main`            | The validated head — the latest merged release. |

### Semver

- `X` **major** — breaking changes (client API, wire format, config surface).
- `Y` **minor** — new, back-compatible functionality. This is the number a
  version line opens with.
- `Z` **patch** — bug fixes on a line, no behavior changes.

The version is defined in exactly one place — `CMakeLists.txt`
(`project(llmp VERSION X.Y.Z ...)`); `src/version.hpp` is generated from it at
configure time. Bump only that line.

### Why a two-number branch

A line's first release is always `vX.Y.0`, so the branch `vX.Y` and the tag
`vX.Y.0` are visually parallel but never identical. Naming a branch with a
patch number (e.g. `v0.2.0`) makes it collide with the release tag of the same
name: `git` cannot tell `refs/heads/v0.2.0` from `refs/tags/v0.2.0`, and
`git checkout v0.2.0` / `git push origin v0.2.0` become ambiguous (the bare
name matches more than one ref). The two-vs-three-segment rule makes that
collision impossible by construction, so no hook or guard is needed.

### Making a release

Start a new line from the validated head:

```sh
git switch -c v0.3 main          # cut the 0.3 line from main
# ... develop on v0.3 ...
```

Ship the line's first release:

```sh
# bump CMakeLists.txt -> project(llmp VERSION 0.3.0 ...)
git commit -am "release: v0.3.0"
git tag -a v0.3.0 -m "v0.3.0: <what shipped>"
git push origin v0.3 v0.3.0      # branch + tag; no collision under this scheme
git switch main
git merge --no-ff v0.3           # merge forward: main = validated head
git push origin main
```

Patch an existing line (ship `0.3.1`):

```sh
git switch v0.3
# ... fix ...; bump CMakeLists.txt VERSION -> 0.3.1
git commit -am "release: v0.3.1"
git tag -a v0.3.1 -m "v0.3.1: <fix>"
git push origin v0.3 v0.3.1
git switch main
git merge --no-ff v0.3
git push origin main
```

`main` always carries the most recent validated release; version-line branches
keep the line's full history.

### CI gating

`.github/workflows/ci.yml` runs the gate on:

- pushes to `main` and any version line — `branches: [main, 'v*']`;
- pushes of release tags — `tags: ['v*.*.*']`;
- every pull request.

Because lines are two-segment and tags three-segment, these patterns never
overlap. Never hard-code a specific `vX.Y` branch into the workflow — `v*`
already covers every current and future line.

### Don'ts

- Don't create a three-segment branch (`v0.2.0`): that name belongs to a tag.
- Don't tag a commit without merging it forward — `main` must reflect every
  shipped tag.
- Don't write the version anywhere except `CMakeLists.txt`.
