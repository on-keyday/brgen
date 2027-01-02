"""Emit CI shards as a JSON array of ``{"runner", "option_set", "config", "part"}`` objects.

Used by CI to build a dynamic matrix that parallelizes each runner *per option
set* (e.g. ebm2rust's std-io / zero-copy / async / async-zero-copy each become
their own job). This is finer-grained than ``list_unictest_runners.py``, which
emits one shard per runner.

A runner that declares no option sets yields a single shard with an empty
``option_set``; CI omits the ``--target-option-set`` filter in that case so the
runner's default set runs. The runner name and option-set names are read from
each referenced ``unictest_runner.json`` so we stay robust against renames.

``config`` is the test config that declares the runner. The results of all
shards are merged into one file whose rows are identified by the runner and the
option set, so a pair declared twice is an error.

``part`` is ``i/n`` for the runners in ``PARTS`` and empty for the others: a job
has 30 minutes, and these compile too slowly to run every input in one.

``artifact`` is the prefix of the name of the result artifact of the shard: the
shards of test/unictest.json and test/unictest_nast.json are merged into the main
results (``unictest-shard``), and those of ``--agent-harness`` into their own
(``agent-harness-shard``), so that a runner can be in both.

``--agent-harness fast|all|none`` adds the shards of test/unictest_agent_harness.json
(the 458 inputs of example/agent_harness/runner_protocol_message.bgn, one large
format file; see test/unictest_agent_harness.md for the times): ``fast`` only the
runners in ``AGENT_HARNESS_FAST`` (every push), ``all`` every runner but those in
``AGENT_HARNESS_EXCLUDED`` (the weekly schedule). It is one
source, so ``--part`` cannot split it: a shard runs all 458 inputs.
"""
import json
import pathlib as pl
import sys

# The number of jobs that share the inputs of a runner (unictest.py --part).
PARTS = {"ebm2kotlin": 3, "ebm2scala": 3, "ebm2wuffs": 4, "ebm2java": 2, "ebm2hike": 3, "ebm2ada": 2, "ebm2elixir": 3, "ebm2ocaml": 3, "ebm2nim": 2, "ebm2d": 2, "ebm2odin": 2, "ebm2julia": 3, "ebm2systemverilog": 3}

DEFAULT_CONFIGS = [pl.Path("test/unictest.json"), pl.Path("test/unictest_nast.json")]

AGENT_HARNESS_CONFIG = pl.Path("test/unictest_agent_harness.json")
# (runner, option set): the fast ones, a few minutes each on 1 core (test/unictest_agent_harness.md)
AGENT_HARNESS_FAST = {("ebm2go", "std-io"), ("ebm2python", ""), ("ebm2rust", "std-io"), ("ebm2cpp", "default"), ("ebm2ts", "typescript-bigint")}
# not run yet: hike does not finish its build in 57 minutes; odin hits the nesting limit of
# Odin (until it is fixed); ts javascript / typescript refuse 207 of the inputs, that have integers of 64 bits (--use-bigint);
# p4, z3, json and ascii are not measured on it yet
AGENT_HARNESS_EXCLUDED = {("ebm2hike", "default"), ("ebm2odin", "default"), ("ebm2odin", "speed"), ("ebm2ts", "javascript"), ("ebm2ts", "typescript"),
                          ("ebm2p4", ""), ("ebm2z3", ""), ("ebm2json", ""), ("ebm2ascii", "default")}


def resolve_file(entry_file: str, work_dir: pl.Path) -> pl.Path:
    return pl.Path(entry_file.replace("$WORK_DIR", str(work_dir))).resolve()


def list_shards(config_path: pl.Path, artifact: str = "unictest-shard", parts: bool = True) -> list[dict]:
    work_dir = config_path.resolve().parent.parent

    with open(config_path, "r", encoding="utf-8") as f:
        config = json.load(f)

    shards = []
    for entry in config.get("runners", []):
        runner_file = resolve_file(entry["file"], work_dir)
        with open(runner_file, "r", encoding="utf-8") as f:
            runner = json.load(f)
        # No declared option sets: one shard, no option-set filter.
        option_sets = [o["name"] for o in runner.get("option_sets") or []] or [""]
        for option_set in option_sets:
            count = PARTS.get(runner["name"], 1) if parts else 1
            for index in range(1, count + 1):
                shards.append(
                    {
                        "runner": runner["name"],
                        "option_set": option_set,
                        "config": config_path.as_posix(),
                        "part": f"{index}/{count}" if count > 1 else "",
                        "artifact": artifact,
                    }
                )
    return shards


def agent_harness_shards(mode: str) -> list[dict]:
    if mode == "none":
        return []
    shards = list_shards(AGENT_HARNESS_CONFIG, artifact="agent-harness-shard", parts=False)
    if mode == "fast":
        return [s for s in shards if (s["runner"], s["option_set"]) in AGENT_HARNESS_FAST]
    if mode == "all":
        return [s for s in shards if (s["runner"], s["option_set"]) not in AGENT_HARNESS_EXCLUDED]
    raise ValueError(f"--agent-harness: fast, all or none, not {mode}")


def main() -> int:
    args = sys.argv[1:]
    mode = "none"
    if "--agent-harness" in args:
        i = args.index("--agent-harness")
        mode = args[i + 1] if i + 1 < len(args) else ""
        del args[i : i + 2]
    configs = [pl.Path(p) for p in args] or DEFAULT_CONFIGS
    shards = {}
    try:
        extra = agent_harness_shards(mode)
    except ValueError as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
    for shard in [s for config in configs for s in list_shards(config)] + extra:
        key = (shard["artifact"], shard["runner"], shard["option_set"], shard["part"])
        if key in shards:
            print(
                f"error: runner {key[1]} with option set '{key[2]}' is in both "
                f"{shards[key]['config']} and {shard['config']}",
                file=sys.stderr,
            )
            return 1
        shards[key] = shard

    json.dump(list(shards.values()), sys.stdout)
    return 0


if __name__ == "__main__":
    sys.exit(main())
