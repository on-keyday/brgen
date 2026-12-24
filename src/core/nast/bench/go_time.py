#!/usr/bin/env python3
""".bgn から Go の code を出すまでの時間を、nast2go と src2json + ebmgen + ebm2go で比べる。

    python src/core/nast/bench/go_time.py [--repeat 15] [--nast-bin DIR] [--ebm-bin DIR]
                                          [--src2json PATH] [--json FILE]

入力は go_churn.py と同じ 5 本。どちらも Release の build で測ること (既定の場所はそう)。

測るのはプロセスの起動から終了までの時間 (壁時計)。プロセスは nast2go が 1 つ、ebm2go の
側が 3 つで、起動の分も入る。起動の分の目安に、各プロセスを --help で動かした時間も出す。
host は他の作業と共有なので、1 周ごとに全部の (入力, 道具) を交互に動かし、中央値を出す
(最小値も添える)。周ごとに順を逆にして、片方がいつも先に動くことを避ける。
混んだ host では壁時計が伸びるので、子プロセスの CPU 時間 (user + sys) の表も出す
(POSIX だけ)。
"""
import argparse
import json
import pathlib
import statistics
import subprocess
import sys
import tempfile
import time

from go_churn import EXE, INPUTS, ROOT, run


try:
    import resource
except ImportError:  # Windows
    resource = None


def child_cpu():
    if resource is None:
        return 0.0
    u = resource.getrusage(resource.RUSAGE_CHILDREN)  # os.times は 10ms 刻みで粗い
    return u.ru_utime + u.ru_stime


def clock(cmd, check=True):
    """(壁時計 ms, CPU ms) と結果。"""
    c, t = child_cpu(), time.perf_counter()
    r = run(cmd) if check else subprocess.run([str(x) for x in cmd], capture_output=True)
    wall = time.perf_counter() - t
    return (wall * 1000, (child_cpu() - c) * 1000), r


def table(title, times, which, rounds):
    stages = ["nast2go", "ebm total", "src2json", "ebmgen", "ebm2go"]
    print(f"{title}: median (min) ms, {rounds} rounds")
    print(f"{'input':<16}" + "".join(f"{s:>18}" for s in stages) + f"{'ratio':>8}")
    for name in [n for n, _, _ in INPUTS] + ["(--help)"]:
        cells, mid = [], {}
        for s in stages:
            v = [t[which] for t in times.get((name, s), [])]
            if v:
                mid[s] = statistics.median(v)
            cells.append(f"{mid[s]:.1f} ({min(v):.1f})" if v else "-")
        ratio = f"{mid['ebm total'] / mid['nast2go']:.1f}x" if "ebm total" in mid and mid["nast2go"] else ""
        print(f"{name:<16}" + "".join(f"{c:>18}" for c in cells) + f"{ratio:>8}")


def main():
    sys.stdout.reconfigure(encoding="utf-8")
    ap = argparse.ArgumentParser()
    ap.add_argument("--repeat", type=int, default=15)
    ap.add_argument("--nast-bin", type=pathlib.Path, default=ROOT / "src/core/nast/build/release/bin")
    ap.add_argument("--ebm-bin", type=pathlib.Path, default=ROOT / "rebrgen/tool")
    ap.add_argument("--src2json", type=pathlib.Path, default=ROOT / "tool" / f"src2json{EXE}")
    ap.add_argument("--json", type=pathlib.Path, help="結果を JSON で書く")
    args = ap.parse_args()

    nast2go = args.nast_bin / f"nast2go{EXE}"
    ebmgen = args.ebm_bin / f"ebmgen{EXE}"
    ebm2go = args.ebm_bin / f"ebm2go{EXE}"
    times: dict[tuple[str, str], list[tuple[float, float]]] = {}

    def add(name, stage, ms):
        times.setdefault((name, stage), []).append(ms)

    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        ast, ebm = tmp / "a.json", tmp / "a.ebm"

        def nast(name):
            ms, _ = clock([nast2go, "-i", ROOT / "example" / name, "-o", tmp / "nast.go", "--package", "bench"])
            add(name, "nast2go", ms)

        def ebm_chain(name):
            t1, r = clock([args.src2json, ROOT / "example" / name])
            ast.write_bytes(r.stdout)  # file に置く時間は数えない
            t2, _ = clock([ebmgen, "-i", ast, "-o", ebm])
            t3, _ = clock([ebm2go, "-i", ebm])
            for stage, ms in (("src2json", t1), ("ebmgen", t2), ("ebm2go", t3), ("ebm total", (t1[0] + t2[0] + t3[0], t1[1] + t2[1] + t3[1]))):
                add(name, stage, ms)

        def startup():
            for stage, exe in (("nast2go", nast2go), ("src2json", args.src2json), ("ebmgen", ebmgen), ("ebm2go", ebm2go)):
                add("(--help)", stage, clock([exe, "--help"], check=False)[0])

        for i in range(args.repeat + 1):
            order = (nast, ebm_chain) if i % 2 == 0 else (ebm_chain, nast)
            for name, _, _ in INPUTS:
                for step in order:
                    step(name)
            startup()
            if i == 0:
                times.clear()  # 1 周目は file cache を温めるだけ

    table("wall clock", times, 0, args.repeat)
    if resource is not None:
        table("CPU time", times, 1, args.repeat)
    if args.json:
        args.json.write_text(json.dumps([{"input": n, "stage": s, "wall_cpu_ms": v} for (n, s), v in times.items()], indent=1),
                             encoding="utf-8")


if __name__ == "__main__":
    try:
        main()
    except RuntimeError as e:
        print(f"error: {e}", file=sys.stderr)
        sys.exit(1)
