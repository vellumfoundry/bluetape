"""Optional Linux host checks against both actual MPC libraries, without a device."""
import argparse
import os
import subprocess

from build import BUILD, FOLDER, SDK, prepare_sdk, run


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--stress", action="store_true", help="Also run five seeds at 48 kHz / 64 frames")
    args = parser.parse_args()
    prepare_sdk()
    # ZIG may name a Zig executable or Python with the ziglang package.
    zig = os.environ.get("ZIG")
    if not zig:
        python = SDK / ".sdk-tools/zigenv/bin/python"
        zig = str(python) if python.exists() else "zig"
    compiler = [zig, "-m", "ziglang"] if os.path.basename(zig).startswith("python") else [zig]
    cases = [[]]
    if args.stress:
        cases += [["--seed", str(seed), "--sr", "48000", "--block", "64", "--notes", "36,40,48"]
                  for seed in (1, 7, 43, 81, 1234)]
    for bits, target, cpu, arch, image in [
        (32, "arm-linux-gnueabihf.2.31", "cortex_a17", "arm/v7", "arm32v7"),
        (64, "aarch64-linux-gnu.2.31", "cortex_a55", "arm64", "arm64v8"),
    ]:
        sim = BUILD / f"host_sim{bits}"
        run(*compiler, "c++", "-target", target, f"-mcpu={cpu}", "-std=c++17", "-O2",
            "-I" + str(SDK / "framework"), SDK / "tools/host-sim/host_sim.cpp",
            "-ldl", "-lpthread", "-o", sim)
        for case in cases:
            result = subprocess.run([
                "docker", "run", "--rm", "--platform", f"linux/{arch}", "--network", "none",
                "-v", f"{sim}:/host_sim:ro", "-v", f"{BUILD / FOLDER}:/plugin:ro",
                f"{image}/debian:bookworm-slim", "/host_sim", f"/plugin/VST/bt-sampler-arm{bits}.so",
                "test", *case], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=180)
            # A crash at process exit can happen after the host prints PASS.
            summary = [line for line in result.stdout.splitlines() if line.startswith("Result:")]
            if result.returncode or len(summary) != 1 or not summary[0].endswith(", 0 warnings, 0 failures)"):
                raise SystemExit(f"ARM{bits} {case}: exit {result.returncode}\n{result.stdout}")
            print(f"ARM{bits} {' '.join(case) or 'default'}: {summary[0]}", flush=True)


if __name__ == "__main__":
    main()
