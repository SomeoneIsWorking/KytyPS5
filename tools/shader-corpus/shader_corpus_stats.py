"""Compile a corpus of guest shader dumps twice (codegen switches off, then as built) and table the
SPIR-V validity and host driver statistics of each.

Inputs are .bin guest code dumps (ASTROHYBRID_SHADER_DUMP or guest-shader-diagnostic names; the
stage comes from the name, the wave size from the dump's .wave file beside it, else wave64) or
directories of them. A shader that does not compile shows the failing step instead of its
validity ("skip dispatch": the translator drops the program, as the game would). Each shader is
compiled by shader_recompiler_compute_tests --corpus-spirv-stats (one process per shader and
setting, with null resources) and the SPIR-V is compiled on the host GPU by kyty_spirv_host_stats under
RADV_DEBUG=shaderstats. Outputs: the table on stdout, <out>/stats.csv, and the .spv modules.
"""

import argparse
import csv
import os
import re
import subprocess
import sys
from pathlib import Path

STAGES = ("vs", "ps", "cs")
HOST_STATS = ("VGPRs", "Spilled SGPRs", "Spilled VGPRs", "Code size", "Instructions",
              "Branches", "Latency", "Inverse Throughput", "Subgroups per SIMD")
DEFAULT_BEFORE = ("KYTY_MOVREL_RETRY=0", "KYTY_MOVREL_BRANCH_TREE=0", "KYTY_MOVREL_SHARED_TREE=0")


def stage_of(path):
    name = path.name
    for stage in STAGES:
        if name.startswith(stage + "_") or f"_{stage}_" in name:
            return stage
    return None


def collect(inputs):
    files = []
    for item in inputs:
        path = Path(item)
        files.extend(sorted(path.glob("*.bin")) if path.is_dir() else [path])
    return [path for path in files if stage_of(path) is not None]


def parse_env(pairs):
    env = {}
    for pair in pairs:
        key, sep, value = pair.partition("=")
        if not sep:
            raise SystemExit(f"not KEY=VALUE: {pair}")
        env[key] = value
    return env


def compile_spirv(tests, shader, spv, env):
    result = subprocess.run([str(tests), "--corpus-spirv-stats", str(shader), str(spv)],
                            env=env, capture_output=True, text=True, check=False)
    validity = "error"
    words = ""
    for line in result.stdout.splitlines():
        fields = line.split(",")
        if len(fields) >= 5 and fields[1] == "extra":
            words, validity = fields[3], fields[4]
        elif len(fields) >= 3 and fields[1] == "error":
            validity = fields[2]
    return validity, words


def host_stats(host, stage, spv, env):
    result = subprocess.run([str(host), stage, str(spv)], env=env, capture_output=True,
                            text=True, check=False)
    stats = {}
    for line in result.stderr.splitlines():
        match = re.match(r"^([A-Za-z -]+): (\d+)$", line)
        if match and match.group(1) in HOST_STATS and match.group(1) not in stats:
            stats[match.group(1)] = int(match.group(2))
    device = next((line[len("device: "):] for line in result.stderr.splitlines()
                   if line.startswith("device: ")), "")
    return stats, device, result.returncode


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("inputs", nargs="+", help=".bin dumps or directories of them")
    parser.add_argument("--tests", required=True, type=Path,
                        help="shader_recompiler_compute_tests binary")
    parser.add_argument("--host-stats", required=True, type=Path,
                        help="kyty_spirv_host_stats binary")
    parser.add_argument("--out", required=True, type=Path, help="directory for .spv and stats.csv")
    parser.add_argument("--before", action="append", metavar="KEY=VALUE",
                        help="environment of the 'before' compile (repeatable; default: "
                             + " ".join(DEFAULT_BEFORE) + ")")
    parser.add_argument("--host-env", action="append", default=[], metavar="KEY=VALUE",
                        help="extra environment for the host compile (repeatable)")
    args = parser.parse_args()

    shaders = collect(args.inputs)
    if not shaders:
        raise SystemExit("no .bin shader dumps with a vs_/ps_/cs_ name found")
    args.out.mkdir(parents=True, exist_ok=True)
    before_env = dict(os.environ, **parse_env(args.before or DEFAULT_BEFORE))
    after_env = dict(os.environ)
    for key in parse_env(args.before or DEFAULT_BEFORE):
        after_env.pop(key, None)
    host_env = dict(os.environ, RADV_DEBUG="shaderstats", MESA_SHADER_CACHE_DISABLE="true")
    host_env.update(parse_env(args.host_env))

    rows = []
    device = ""
    for shader in shaders:
        stage = stage_of(shader)
        row = {"shader": shader.stem, "stage": stage}
        for label, env in (("before", before_env), ("after", after_env)):
            spv = args.out / f"{shader.stem}.{label}.spv"
            validity, words = compile_spirv(args.tests, shader, spv, env)
            row[f"{label} spirv-val"] = validity
            row[f"{label} words"] = words
            stats = {}
            if validity == "valid":
                stats, device, code = host_stats(args.host_stats, stage, spv, host_env)
                if code != 0:
                    row[f"{label} spirv-val"] = "host-failed"
            for key in HOST_STATS:
                row[f"{label} {key}"] = stats.get(key, "")
        rows.append(row)

    columns = list(rows[0].keys())
    with open(args.out / "stats.csv", "w", newline="", encoding="utf-8") as file:
        writer = csv.DictWriter(file, fieldnames=columns)
        writer.writeheader()
        writer.writerows(rows)

    print(f"device: {device}")
    shown = ("VGPRs", "Spilled SGPRs", "Spilled VGPRs", "Instructions", "Inverse Throughput")
    header = ["shader", "valid b/a", "words b/a"] + [f"{key} b/a" for key in shown]
    print(" | ".join(header))
    print(" | ".join("---" for _ in header))
    for row in rows:
        cells = [row["shader"],
                 f"{row['before spirv-val']}/{row['after spirv-val']}",
                 f"{row['before words']}/{row['after words']}"]
        cells += [f"{row[f'before {key}']}/{row[f'after {key}']}" for key in shown]
        print(" | ".join(str(cell) for cell in cells))
    invalid = [row["shader"] for row in rows if row["after spirv-val"] != "valid"]
    return 1 if invalid else 0


if __name__ == "__main__":
    sys.exit(main())
