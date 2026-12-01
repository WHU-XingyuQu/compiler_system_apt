"""Compile unchanged course cases to RV64 and compare actual output and exit codes.

The bundled Linux runtime is a local substitute for the course libtoyc.a.
Timing is diagnostic: only the course platform can establish an official score.
"""

import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import time
import zipfile


def run(command, *, data=None, timeout=30):
    start = time.perf_counter()
    result = subprocess.run(command, input=data, capture_output=True, timeout=timeout)
    return result, time.perf_counter() - start


def checked(command, **kwargs):
    result, elapsed = run(command, **kwargs)
    if result.returncode:
        raise RuntimeError(f"{command}: exit {result.returncode}\n{result.stderr.decode(errors='replace')}")
    return result, elapsed


def bucket(ratio):
    for threshold, score in [(0.8, 100), (0.7, 90), (0.5, 80), (0.3, 70), (0.15, 60)]:
        if ratio >= threshold:
            return score
    return 40


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("compiler", type=Path)
    parser.add_argument("archive", type=Path)
    parser.add_argument("--suite", choices=["functional", "performance", "all"], default="all")
    parser.add_argument("--cc", default="riscv64-linux-gnu-gcc")
    parser.add_argument("--qemu", default="qemu-riscv64")
    parser.add_argument("--work", type=Path, default=Path("build-codegen-check"))
    parser.add_argument("--runtime", type=Path, default=Path(__file__).resolve().parents[1] / "runtime/toyc.S")
    parser.add_argument("--timeout", type=float, default=20)
    parser.add_argument("--benchmark", action="store_true")
    args = parser.parse_args()
    args.compiler = args.compiler.resolve()
    args.work.mkdir(parents=True, exist_ok=True)
    args.work = args.work.resolve()
    args.runtime = args.runtime.resolve()
    cc = shutil.which(args.cc)
    qemu = shutil.which(args.qemu)
    if not cc or not qemu:
        parser.error("cross GCC and qemu-riscv64 must be available (or supplied by absolute path)")
    link_flags = ["-march=rv64gc", "-mabi=lp64d", "-nostdlib", "-static", "-Wl,-e,_start"]
    records = []
    source_hashes = {}
    with zipfile.ZipFile(args.archive) as archive:
        names = sorted(n for n in archive.namelist() if n.startswith("codegen/") and n.endswith(".c"))
        for name in names:
            performance = "/performance/" in name
            if args.suite != "all" and performance != (args.suite == "performance"):
                continue
            source = archive.read(name)
            source_hashes[name] = hashlib.sha256(source).hexdigest()
            stem = Path(name).stem
            variants = [True] if performance else [False, True]
            for optimize in variants:
                variant = "opt" if optimize else "baseline"
                directory = args.work / stem / variant
                directory.mkdir(parents=True, exist_ok=True)
                assembly = directory / "program.s"
                binary = directory / "program"
                try:
                    generated, _ = checked([str(args.compiler), "-asm", *(["-opt"] if optimize else [])], data=source)
                    if generated.stderr:
                        raise RuntimeError(f"compiler stderr: {generated.stderr!r}")
                    assembly.write_bytes(generated.stdout)
                    checked([cc, *link_flags, str(assembly), str(args.runtime), "-o", str(binary)])
                    reference = directory / "gcc-o2"
                    if performance and args.benchmark:
                        reference_source = directory / "reference.c"
                        reference_source.write_bytes(b"int getint(void); void putint(int);\n" + source)
                        checked([cc, *link_flags, "-O2", "-ffreestanding", str(reference_source),
                                 str(args.runtime), "-o", str(reference)])
                except (RuntimeError, subprocess.TimeoutExpired) as error:
                    records.append({"case": name, "variant": variant, "passed": False, "error": str(error)})
                    print(f"FAIL {stem} [{variant}]: {error}", flush=True)
                    continue
                prefixes = [name[:-2] + f".{index}" for index in (1, 2, 3)] if performance else [name[:-2]]
                for index, prefix in enumerate(prefixes, 1):
                    data = archive.read(prefix + ".in")
                    expected = archive.read(prefix + ".out")
                    expected_exit = int(archive.read(prefix + ".exit"))
                    record = {"case": name, "variant": variant, "input_index": index,
                              "input_sha256": hashlib.sha256(data).hexdigest(), "input": data.decode(),
                              "expected_stdout": expected.decode(), "expected_exit": expected_exit}
                    try:
                        actual, elapsed = run([qemu, str(binary)], data=data, timeout=args.timeout)
                        record.update(stdout=actual.stdout.decode(errors="replace"), exit=actual.returncode,
                                      stderr=actual.stderr.decode(errors="replace"), seconds=elapsed)
                        record["passed"] = actual.stdout == expected and actual.returncode == expected_exit and not actual.stderr
                        if performance and args.benchmark:
                            baseline, baseline_time = run([qemu, str(reference)], data=data, timeout=args.timeout)
                            baseline_ok = baseline.stdout == expected and baseline.returncode == expected_exit and not baseline.stderr
                            record.update(gcc_seconds=baseline_time, gcc_passed=baseline_ok)
                            if baseline_ok and record["passed"]:
                                record.update(ratio=baseline_time / elapsed, local_bucket=bucket(baseline_time / elapsed))
                    except subprocess.TimeoutExpired:
                        record.update(passed=False, error=f"exceeded {args.timeout}s")
                    records.append(record)
                    status = "PASS" if record["passed"] else "FAIL"
                    timing = f" {record['seconds']:.3f}s" if "seconds" in record else ""
                    if "ratio" in record:
                        timing += f" gcc={record['gcc_seconds']:.3f}s R={record['ratio']:.3f} bucket={record['local_bucket']}"
                    print(f"{status} {stem} [{variant}] input={index}{timing}", flush=True)
                    if not record["passed"]:
                        print(json.dumps(record, ensure_ascii=False), flush=True)
    passed = sum(r["passed"] for r in records)
    performance_rows = [r for r in records if "/performance/" in r["case"]]
    performance_score = None
    if performance_rows and args.benchmark:
        performance_score = (sum(r.get("local_bucket", 0) for r in performance_rows) / len(performance_rows)
                             if len(performance_rows) == 30 and all(r.get("passed") and r.get("gcc_passed") for r in performance_rows) else 0)
    report = {"status": "LOCAL_VERIFIED" if passed == len(records) else "FAILED",
              "archive_sha256": hashlib.sha256(args.archive.read_bytes()).hexdigest(),
              "compiler_sha256": hashlib.sha256(args.compiler.read_bytes()).hexdigest(),
              "runtime_sha256": hashlib.sha256(args.runtime.read_bytes()).hexdigest(),
              "runtime_origin": "project-local Linux RV64 substitute; not the course libtoyc.a",
              "qemu": qemu, "cross_gcc": cc, "passed": passed, "total": len(records),
              "source_sha256": source_hashes, "local_performance_score": performance_score,
              "timing_scope": "one QEMU process per input; includes process launch; not an official platform score",
              "records": records}
    (args.work / "report.json").write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
    print(f"{report['status']}: {passed}/{len(records)} runs; local performance={performance_score}", flush=True)
    return 0 if passed == len(records) else 1


if __name__ == "__main__":
    raise SystemExit(main())
