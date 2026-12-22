"""Build both MPC targets, test the native plugin and package one install folder."""
import hashlib
import json
import os
from pathlib import Path
import platform
import shlex
import shutil
import subprocess
import sys
import zipfile


ROOT = Path(__file__).resolve().parents[1]
SDK = Path(os.environ.get("MPC_SDK", ROOT / ".sdk")).resolve()
SDK_COMMIT = "0e1866d2bb7d7527b4a1bde532aa754516bd0544"
FOLDER = "Vellum - VST - BT Sampler"
BUILD = ROOT / "build"


def run(*args):
    subprocess.run(args, cwd=ROOT, check=True)


def prepare_sdk():
    if not SDK.exists() and "MPC_SDK" not in os.environ:
        run("git", "clone", "--depth", "1", "--branch", "v1.2",
            "https://github.com/inmusic-software/mpc-plugin-builder-sdk.git", SDK)
    commit = subprocess.check_output(["git", "-C", SDK, "rev-parse", "HEAD"], text=True).strip()
    if commit != SDK_COMMIT:
        raise SystemExit(f"Expected stock MPC SDK v1.2 ({SDK_COMMIT}) at {SDK}")
    run("git", "-C", SDK, "diff", "--exit-code", "--stat", "HEAD", "--", "framework", "tools")


def test():
    compiler = shlex.split(os.environ.get("CXX", "c++"))
    for source in sorted((ROOT / "tests").glob("test_*.cpp")):
        binary = BUILD / source.stem
        args = [*compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O2",
                "-pthread", "-Isrc", "-I" + str(SDK / "framework"), source]
        if source.stem == "test_state":
            args.append("src/libsbc_wrapper.cpp")
        if platform.system() == "Linux":
            args.append("-ldl")
        run(*args, "-o", binary)
        run(binary)
    sim = SDK / ".sdk-tools/host_sim"
    lib = BUILD / "native" / ("bt-sampler.dylib" if sys.platform == "darwin" else "bt-sampler.so")
    run(sim, lib, "test", "--wav", BUILD / "test.wav")
    info = json.loads(subprocess.check_output([sim, lib, "describe"]))
    (BUILD / "description.json").write_text(json.dumps(info, indent=2) + "\n")
    run(sys.executable, "tests/check_release.py")


def manual_archive(version):
    # The download carries the product name. The MPC still looks up BT Sampler.
    return ROOT / "dist" / f"bluetape-{version}-mpc-sdk.zip"


def package():
    out = manual_archive(json.loads((ROOT / "plugin.json").read_text())["version"])
    out.parent.mkdir(exist_ok=True)
    folder = BUILD / FOLDER
    files = sorted(p for p in folder.rglob("*") if p.is_file())
    # Stable order and timestamps. No parent directories, Mac metadata or second zip.
    with zipfile.ZipFile(out, "w") as archive:
        for path in files:
            entry = zipfile.ZipInfo(path.relative_to(BUILD).as_posix())
            entry.external_attr = (0o100755 if path.suffix == ".so" else 0o100644) << 16
            archive.writestr(entry, path.read_bytes(), compress_type=zipfile.ZIP_DEFLATED)
    with zipfile.ZipFile(out) as archive:
        if archive.testzip() or len(archive.namelist()) != len(files):
            raise SystemExit("Install archive failed its integrity check")
        for path in files:
            if archive.read(path.relative_to(BUILD).as_posix()) != path.read_bytes():
                raise SystemExit(f"Archive mismatch: {path.name}")
    digest = hashlib.sha256(out.read_bytes()).hexdigest()
    out.with_suffix(".zip.sha256").write_text(f"{digest}  {out.name}\n")
    print(f"Verified {out}\nSHA-256: {digest}")


def main():
    prepare_sdk()
    run(sys.executable, SDK / "tools/build.py", ROOT)
    licenses = BUILD / FOLDER / "Content/licenses"
    shutil.copyfile(ROOT / "LICENSE", licenses / "Vellum.txt")
    test()
    package()


if __name__ == "__main__":
    main()
