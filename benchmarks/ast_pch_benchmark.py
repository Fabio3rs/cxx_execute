#!/usr/bin/env python3
"""cxx_make_module's AST extraction, with and without a precompiled prefix.

For each library, the same unit (the headers the facade is generated from) is
dumped five ways:

  1. full        clang -ast-dump=json, nothing left out
  2. skip        + -skip-function-bodies (cxx_make_module --ast-pch=off)
  3. pch         the external headers from a PCH, bodies kept
  4. pch+skip    both
  5. tool        cxx_make_module end to end: --ast-pch=off, then --ast-pch=on
                 with the PCH built (cold) and reused from the cache (warm)

Variants 1-4 run Clang directly, piped into ast_dump_reader (the generator's
streaming reader): JSON size, Clang's wall time and peak memory, the reader's
CPU time, and the inventory of the package's declarations (must be identical
across the four). The PCH of 3-4 is built here from the prefix cxx_make_module
chose (its own cost reported separately). Variant 5 also checks that the
interface generated with the prefix is the one without it, and that
--ast-pch=verify passes.

Inputs (installed libraries; nothing is built here):
  --xlnt PREFIX           an xlnt installation (cxx_make_module --build-install)
  --cpprequests PREFIX    a CppRequests installation (with its module)
"""
import argparse
import json
import math
import os
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path


def median(values):
    return statistics.median(values) if values else float("nan")


def p95(values):
    if not values:
        return float("nan")
    ordered = sorted(values)
    return ordered[min(len(ordered) - 1, math.ceil(0.95 * len(ordered)) - 1)]


def waited(proc):
    """Waits for proc with wait4: (exit code, peak RSS in MB, its children
    included)."""
    _, status, usage = os.wait4(proc.pid, 0)
    proc.returncode = os.waitstatus_to_exitcode(status)
    return proc.returncode, usage.ru_maxrss / 1024


def dump(command, reader, cwd):
    """Clang piped into the reader."""
    start = time.perf_counter()
    clang = subprocess.Popen(command, cwd=cwd, stdout=subprocess.PIPE,
                             stderr=subprocess.PIPE)
    parse = subprocess.Popen(reader, stdin=clang.stdout, stdout=subprocess.PIPE,
                             cwd=cwd)
    clang.stdout.close()
    err = clang.stderr.read()
    code, rss = waited(clang)
    clang_s = time.perf_counter() - start
    out, _ = parse.communicate()
    wall = time.perf_counter() - start
    if code != 0 or parse.returncode != 0:
        sys.exit("failed: " + " ".join(command) + "\n" + err.decode()[-2000:])
    result = json.loads(out)
    result.update(clang_s=clang_s, clang_rss_mb=rss, wall_s=wall)
    return result


def timed(command, cwd, env=None):
    start = time.perf_counter()
    proc = subprocess.Popen(command, cwd=cwd, env=env, stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE, text=True)
    out = proc.stdout.read()
    err = proc.stderr.read()
    code, rss = waited(proc)
    return code, time.perf_counter() - start, rss, out, err


def cases(args):
    out = []
    if args.xlnt:
        prefix = Path(args.xlnt)
        out.append(dict(
            name="xlnt", pc=prefix / "lib/pkgconfig", package="xlnt",
            roots=[prefix / "include"], prelude=[], headers=["<xlnt/xlnt.hpp>"],
            tool=["--package=xlnt", "--header=<xlnt/xlnt.hpp>"]))
    if args.cpprequests:
        prefix = Path(args.cpprequests)
        headers = ['"%s"' % h for h in (
            "CppRequests.hpp", "CurlHttpRequest.hpp", "HttpConstants.hpp",
            "RequestBody.hpp", "Response.hpp", "SseParser.hpp",
            "cpprequests_config.hpp")]
        prelude = ["#ifdef PREFER_POCO", "#undef PREFER_POCO", "#endif"]
        base = ["--package=cpprequests", "--force"]
        base += ["--prelude=" + p for p in prelude]
        base += ["--header=" + h for h in headers]
        common = dict(pc=prefix / "lib/pkgconfig", package="cpprequests",
                      roots=[prefix / "include/cpprequests"], prelude=prelude,
                      headers=headers)
        out.append(dict(name="cpprequests", tool=base, **common))
        # The hand-written module's choices: its dependency names too.
        deps = ["CURL", "CURLcode", "CURLoption", "curl_off_t",
                "nlohmann::json", "nlohmann::ordered_json"]
        out.append(dict(name="cpprequests (re-exported dependencies)",
                        tool=base + ["--export-dependency=" + d for d in deps],
                        compare=True, **common))
    return out


def run_case(case, args, work):
    env = dict(os.environ)
    env["PKG_CONFIG_PATH"] = str(case["pc"])
    env["XDG_CACHE_HOME"] = str(work / "cache")
    env["XDG_DATA_HOME"] = str(work / "data")
    cflags = subprocess.run(["pkg-config", "--cflags", case["package"]], env=env,
                            capture_output=True, text=True, check=True).stdout.split()
    flags = [args.clang, "-std=c++23"] + cflags
    tool = [args.tool] + case["tool"] + ["--compiler", args.clang, "--no-validate"]
    if case.get("compare"):
        manual = subprocess.run(
            ["pkg-config", "--variable=cxx_module_cpprequests", "cpprequests"],
            env=env, capture_output=True, text=True, check=True).stdout.strip()
        tool.append("--compare=" + manual)
    counter = iter(range(1 << 30))

    def tool_run(mode, fresh_pch=False):
        if fresh_pch:
            for sub in ("pch", "ast-prefix"):
                shutil.rmtree(work / "cache/cxx_execute" / sub, ignore_errors=True)
        out = work / ("out-%d" % next(counter))
        code, wall, rss, _, err = timed(tool + ["--ast-pch=" + mode, "--output", str(out)],
                                        work, env)
        if code != 0:
            sys.exit("cxx_make_module failed (%s):\n%s" % (mode, err))
        gen = json.loads((out / "generation.json").read_text())
        interface = next((out / "modules").glob("*.cppm")).read_text()
        return dict(wall_s=wall, rss_mb=rss, ast=gen["ast"], err=err,
                    interface=interface, exported=len(gen["report"]["exports"])
                    if isinstance(gen["report"].get("exports"), list) else None)

    # The tool decides the prefix; its first run also warms the compiler
    # identity (cached per toolchain, as for any later run).
    first = tool_run("on", fresh_pch=True)
    prefix_header = Path(first["ast"]["prefix"]["header"])
    unit = work / "unit.cpp"
    unit.write_text("".join(l + "\n" for l in case["prelude"]) +
                    "".join("#include %s\n" % h for h in case["headers"]))
    headers = work / "headers.cpp"
    headers.write_text("".join("#include %s\n" % h for h in case["headers"]))
    prefix = work / "prefix.hpp"
    prefix.write_text(prefix_header.read_text())
    pch = work / "prefix.pch"

    result = dict(case=case["name"], samples=args.samples,
                  precompiled=first["ast"]["prefix"]["precompiled"],
                  candidates=first["ast"]["prefix"]["candidates"],
                  skipped=first["ast"]["prefix"].get("skipped", []),
                  kept_out=len(first["ast"]["prefix"].get("kept-out", [])))

    def sample(fn):
        for _ in range(args.warmups):
            fn()
        return [fn() for _ in range(args.samples)]

    # The PCH alone (what variants 3-4 read).
    def build_pch():
        code, wall, rss, _, err = timed(flags + ["-x", "c++-header", str(prefix),
                                                 "-o", str(pch)], work)
        if code != 0:
            sys.exit("PCH build failed:\n" + err)
        return dict(wall_s=wall, rss_mb=rss)

    builds = sample(build_pch)
    result["pch_build"] = dict(
        median_s=median([b["wall_s"] for b in builds]),
        p95_s=p95([b["wall_s"] for b in builds]),
        rss_mb=max(b["rss_mb"] for b in builds), size_mb=pch.stat().st_size / 1e6)

    reader = [args.reader] + [str(r) for r in case["roots"]]
    dump_flags = ["-fsyntax-only", "-Xclang", "-ast-dump=json"]
    skip = ["-Xclang", "-skip-function-bodies"]
    use = ["-include-pch", str(pch)]
    variants = {
        "1 full": flags + dump_flags + [str(unit)],
        "2 skip": flags + dump_flags + skip + [str(unit)],
        "3 pch": flags + use + dump_flags + [str(headers)],
        "4 pch+skip": flags + use + dump_flags + skip + [str(headers)],
    }
    result["variants"] = {}
    for name, command in variants.items():
        runs = sample(lambda: dump(command, reader, work))
        result["variants"][name] = dict(
            mb=runs[0]["bytes"] / 1e6,
            clang_median_s=median([r["clang_s"] for r in runs]),
            clang_p95_s=p95([r["clang_s"] for r in runs]),
            parse_cpu_median_s=median([r["parse_cpu_ms"] / 1e3 for r in runs]),
            wall_median_s=median([r["wall_s"] for r in runs]),
            clang_rss_mb=max(r["clang_rss_mb"] for r in runs),
            declarations=runs[0]["declarations"], owned=runs[0]["owned"],
            digest=runs[0]["digest"])
    digests = {v["digest"] for v in result["variants"].values()}
    result["inventory_identical"] = len(digests) == 1

    # End to end.
    tools = {}
    tools["off"] = sample(lambda: tool_run("off"))
    tools["cold"] = sample(lambda: tool_run("on", fresh_pch=True))
    tools["warm"] = sample(lambda: tool_run("on"))
    result["tool"] = {}
    for name, runs in tools.items():
        result["tool"][name] = dict(
            median_s=median([r["wall_s"] for r in runs]),
            p95_s=p95([r["wall_s"] for r in runs]),
            rss_mb=max(r["rss_mb"] for r in runs),
            dump_ms=median([r["ast"]["milliseconds"] for r in runs]),
            analysis_ms=median([r["ast"].get("prefix", {}).get("analysis-milliseconds", 0)
                                for r in runs]),
            check_ms=median([r["ast"].get("prefix", {}).get("check-milliseconds", 0)
                             for r in runs]),
            pch_ms=median([r["ast"].get("prefix", {}).get("pch-milliseconds", 0)
                           for r in runs]),
            method=runs[0]["ast"]["method"],
            pch=runs[0]["ast"].get("prefix", {}).get("pch"))
    off, cold, warm = (result["tool"][k]["median_s"] for k in ("off", "cold", "warm"))
    result["interface_identical"] = all(
        r["interface"] == tools["off"][0]["interface"]
        for runs in tools.values() for r in runs)
    result["amortized_s"] = {str(n): (cold + (n - 1) * warm) / n for n in (1, 2, 5, 10)}
    result["break_even_runs"] = (math.ceil((cold - warm) / (off - warm))
                                 if off > warm else None)
    if case.get("compare"):
        result["comparison"] = [l for l in tools["warm"][0]["err"].splitlines()
                                if "compared with" in l]
    verify = timed(tool + ["--ast-pch=verify", "--output", str(work / "verify")], work, env)
    result["verify"] = verify[0] == 0
    if verify[0] != 0:
        result["verify_error"] = verify[4][-2000:]
    return result


def report(results):
    lines = []
    for r in results:
        lines.append("## %s: %d of %d external headers precompiled" %
                     (r["case"], r["precompiled"], r["candidates"]))
        lines.append("")
        lines.append("| Variant | JSON (MB) | Clang (s, median/p95) | Reader CPU (s) | "
                     "Wall (s) | Clang RSS (MB) | Package declarations |")
        lines.append("|---|---:|---:|---:|---:|---:|---|")
        for name, v in r["variants"].items():
            lines.append("| %s | %.1f | %.2f / %.2f | %.2f | %.2f | %.0f | %d (%s) |" % (
                name, v["mb"], v["clang_median_s"], v["clang_p95_s"],
                v["parse_cpu_median_s"], v["wall_median_s"], v["clang_rss_mb"],
                v["owned"], v["digest"]))
        b = r["pch_build"]
        lines.append("")
        lines.append("PCH: %.2f s (p95 %.2f), %.1f MB, RSS %.0f MB. Inventory identical: %s." % (
            b["median_s"], b["p95_s"], b["size_mb"], b["rss_mb"], r["inventory_identical"]))
        lines.append("")
        lines.append("| cxx_make_module | Total (s, median/p95) | RSS (MB) | Dump (ms) | "
                     "Analysis (ms) | Check (ms) | PCH (ms) |")
        lines.append("|---|---:|---:|---:|---:|---:|---:|")
        for name, t in r["tool"].items():
            lines.append("| %s | %.2f / %.2f | %.0f | %.0f | %.0f | %.0f | %.0f |" % (
                name, t["median_s"], t["p95_s"], t["rss_mb"], t["dump_ms"],
                t["analysis_ms"], t["check_ms"], t["pch_ms"]))
        lines.append("")
        lines.append("Amortized (s/run): " + ", ".join(
            "%s runs %.2f" % (n, s) for n, s in r["amortized_s"].items()) +
            "; break-even after %s runs." % r["break_even_runs"])
        lines.append("Same interface with and without: %s; --ast-pch=verify: %s." % (
            r["interface_identical"], "pass" if r["verify"] else "FAIL"))
        for c in r.get("comparison", []):
            lines.append(c)
        lines.append("")
    return "\n".join(lines)


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--tool", required=True, help="cxx_make_module")
    p.add_argument("--reader", required=True, help="ast_dump_reader")
    p.add_argument("--clang", required=True)
    p.add_argument("--xlnt")
    p.add_argument("--cpprequests")
    p.add_argument("--samples", type=int, default=5)
    p.add_argument("--warmups", type=int, default=1)
    p.add_argument("--output")
    args = p.parse_args()
    args.tool = str(Path(args.tool).resolve())
    args.reader = str(Path(args.reader).resolve())
    results = []
    for case in cases(args):
        with tempfile.TemporaryDirectory(prefix="ast-pch-bench-") as tmp:
            print("# " + case["name"], file=sys.stderr, flush=True)
            results.append(run_case(case, args, Path(tmp)))
    text = report(results)
    print(text)
    if args.output:
        Path(args.output).write_text(json.dumps(results, indent=1) + "\n")


if __name__ == "__main__":
    main()
