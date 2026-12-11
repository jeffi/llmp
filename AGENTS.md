# Instructions for agents working in this repository

## The operator's live proxy is your own transport — do not disturb it

`llmp` on **port 4000** (`127.0.0.1:4000`, backends on 8080-8083) is the gateway serving
this agent's inference. Killing it ends the session's own model connection mid-task, and
restarting it requires the operator.

- **Never kill a process by name pattern.** No `pkill llmp`, `pkill mockllama`,
  `pkill -f <anything matching llmp>`, `killall`, `pgrep | xargs kill`. A pattern like
  `pkill -f 'build/mac-release/llmp'` matches the operator's live proxy, because it is
  launched as `./build/mac-release/llmp --port 4000 …`. This has been done, and it took the
  session's transport down.
- **Kill only PIDs you recorded from a spawn you started**:
  `./build/.../llmp … & echo $! > /tmp/probe.pid` … `kill $(cat /tmp/probe.pid)`.
  Container-internal `pkill` is fine (`docker exec` runs in another PID namespace), but do
  not reach for the same pattern on the host.
- **Never send traffic to port 4000** to "check" anything — it is a production proxy with
  real backends, not a test instance.
- **Probe instances bind unusual ports** (180xx-185xx), never 4000, never a fixed port that
  a test suite also uses, and are always stopped by recorded PID.

## Reproducing CI locally

- Docker cannot bind-mount this repo (`mounts denied`); `git archive HEAD | docker exec -i
  <ctr> tar -x -C /src` into a named volume works instead.
- `--cpus 2` still reports `nproc=18`, which changes how timing-sensitive tests behave. Use
  `--cpuset-cpus 0,1` when the core count is the variable.
- A killed test leaves orphaned `mockllama`/`llmp` children that inherit stdout, so a
  `$(…)`-captured run never returns. Redirect a child's output to a file and reap between runs.

## Long-running commands

Launch with `nohup … > /tmp/out.log 2>&1 &` and then verify the job is alive before reporting
it as running. `git push` needs `GIT_TERMINAL_PROMPT=0` and a `timeout`: it can hang on auth
and hold the shell.
