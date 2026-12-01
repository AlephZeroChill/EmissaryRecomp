# Rollback benchmark

`bench.py` measures rollback on EmissaryRecomp and on Brawl Online's Dolphin by replaying Brawl Online replays
(`.brep`). Playback rebuilds the recorded match. From then on, every frame rolls back a fixed number of frames and runs
them again with the recorded inputs. Both engines time this with the same probe (`UnifiedBenchmark.h`), and every run
must match the replay's own checksums. See the docstring in `bench.py` for details.

Linux only. It needs a brawlonline.net checkout at `../brawlonline.net` (with `origin/main` fetched
and its harness's `run/template-user`), and a Brawl Online install for its online card and netplay save.

```sh
python3 tools/fetch_brawl_online.py build/rbbench-core --repo . --commit <brawl_online.lock commit> --app-version <its appVersion>
python3 tools/rollback_bench/bench.py instrument build/rbbench-core
cmake -DBUILD_DIR=$PWD/build/rbbench -DBRAWL_ONLINE=$PWD/build/rbbench-core -P build.cmake
python3 tools/rollback_bench/bench.py dolphin-build
python3 tools/rollback_bench/bench.py prepare
python3 tools/rollback_bench/bench.py campaign --replay <.brep files or folders> --distances 0,2,4,7 --affinity <cpus>
python3 tools/rollback_bench/bench.py report
```

Distance 0 plays each frame once. Results go to `build/rollback-bench/` and name each replay by a hash of its
contents, not by its file name.

## Comparing two builds

`ab.py` answers "is this change faster, and is the game still exact?" with one command:

```sh
python3 tools/rollback_bench/ab.py ab base=origin/master new=. --until 0.5
python3 tools/rollback_bench/ab.py check my-branch
```

A config is a source tree (with its uncommitted changes), a git ref, a folder with a built `WiiCompiled`, or
`dolphin`; `name=what:K=V` adds environment variables to its runs, so one binary can be compared with a switch on and
off. Binaries are kept by a key of their sources, so the same sources are built once. Runs of all configs are
interleaved and compared in pairs, and the answer is a difference with a 95 % interval and a verdict. Any run that
does not match its replay's checksums fails the comparison. `--until W` adds rounds until every interval is within +-W %
(or `--max-rounds`). `check` is one run of one replay, for after a rebase.

Run a config against itself (`ab a=X a2=X`) to see how small a difference a campaign can resolve. A rebuilt binary can
also differ by a percent or more from code layout alone: where a change has a run-time switch, compare one binary
with the switch on and off.

The setup of the PC (game folder, core copy, replays, CPU sets, locks) is in `build/rollback-bench/ab.json`; the top of
`ab.py` lists its fields. `ab.py log` shows earlier comparisons and `ab.py bins` the binaries kept.
