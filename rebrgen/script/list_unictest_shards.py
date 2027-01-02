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
"""
import json
import pathlib as pl
import sys

# The number of jobs that share the inputs of a runner (unictest.py --part).
PARTS = {"ebm2kotlin": 3, "ebm2scala": 3, "ebm2wuffs": 4, "ebm2java": 2, "ebm2hike": 3, "ebm2ada": 2, "ebm2elixir": 3, "ebm2ocaml": 3, "ebm2nim": 2, "ebm2d": 2, "ebm2odin": 2, "ebm2julia": 3}

DEFAULT_CONFIGS = [pl.Path("test/unictest.json"), pl.Path("test/unictest_nast.json")]


def resolve_file(entry_file: str, work_dir: pl.Path) -> pl.Path:
    return pl.Path(entry_file.replace("$WORK_DIR", str(work_dir))).resolve()


def list_shards(config_path: pl.Path) -> list[dict]:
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
            count = PARTS.get(runner["name"], 1)
            for index in range(1, count + 1):
                shards.append(
                    {
                        "runner": runner["name"],
                        "option_set": option_set,
                        "config": config_path.as_posix(),
                        "part": f"{index}/{count}" if count > 1 else "",
                    }
                )
    return shards


def main() -> int:
    configs = [pl.Path(p) for p in sys.argv[1:]] or DEFAULT_CONFIGS
    shards = {}
    for shard in (s for config in configs for s in list_shards(config)):
        key = (shard["runner"], shard["option_set"], shard["part"])
        if key in shards:
            print(
                f"error: runner {key[0]} with option set '{key[1]}' is in both "
                f"{shards[key]['config']} and {shard['config']}",
                file=sys.stderr,
            )
            return 1
        shards[key] = shard

    json.dump(list(shards.values()), sys.stdout)
    return 0


if __name__ == "__main__":
    sys.exit(main())
