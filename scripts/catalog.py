"""Validate Open MPC packages made from the exact manual install archive."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile

from build import BUILD, FOLDER, ROOT, manual_archive, run

PLUGIN_ID = "vellum-bt-sampler"
TOOLS_COMMIT = "d4340b735928a45df1495158c3c875bf51b01114"


def compare_payload(manual, candidate, binary):
    with zipfile.ZipFile(manual) as source, zipfile.ZipFile(candidate) as package:
        names = package.namelist()
        if package.testzip() or len(names) != len(set(names)):
            raise SystemExit(f"Corrupt or ambiguous Open MPC archive: {candidate}")
        libraries = [n for n in names if n.endswith(".so")]
        if len(libraries) != 1 or not libraries[0].endswith(f"/{FOLDER}/{binary}"):
            raise SystemExit(f"Wrong library: {libraries}")
        prefix = libraries[0][:-len(FOLDER + "/" + binary)]
        for name in source.namelist():
            # The catalog rewrites plugin.json to describe a single CPU.
            if name == f"{FOLDER}/plugin.json" or (name.endswith(".so") and not name.endswith(binary)):
                continue
            if package.read(prefix + name) != source.read(name):
                raise SystemExit(f"Open MPC packaging changed {name}")
        for name in names:
            if not name.endswith((".png", ".so")) and b"\xe2\x80\x94" in package.read(name):
                raise SystemExit(f"Check punctuation in {name}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo", required=True, help="GitHub owner/repository")
    parser.add_argument("--tools", type=Path, default=BUILD / "open-mpc", help="Open MPC repository")
    parser.add_argument("--out", type=Path, default=ROOT / "dist")
    args = parser.parse_args()
    if not re.fullmatch(r"[a-zA-Z0-9-]+/[a-zA-Z0-9_.-]+", args.repo):
        parser.error("Expected a GitHub owner/repository")
    checkout = args.tools.resolve()
    revision = subprocess.check_output(["git", "-C", checkout, "rev-parse", "HEAD"], text=True).strip()
    if revision != TOOLS_COMMIT:
        raise SystemExit(f"Expected Open MPC tools at {TOOLS_COMMIT}")
    run("git", "-C", checkout, "diff", "--exit-code", "--stat", "HEAD", "--", "tools")
    tools = checkout / "tools"
    metadata = json.loads((ROOT / "plugin.json").read_text())
    version = metadata["version"]
    manual = manual_archive(version)
    with zipfile.ZipFile(manual) as z:
        if json.loads(z.read(f"{FOLDER}/plugin.json")) != metadata:
            raise SystemExit("Rebuild the manual archive first")
    with tempfile.TemporaryDirectory(dir=BUILD) as work:
        run(sys.executable, tools / "sdk_release.py", manual, "--version", version, "--id", PLUGIN_ID,
            "--repo", args.repo, "--license", metadata["license"], "-o", work, "--min-os", "3.10.1",
            "--user-data", "Exports", "--requires",
            "Standalone MPC with a compatible Bluetooth adapter and firmware. Saves kits and WAVs to your drive.")
        packages = [manual]
        for arch, binary in (("armv7", metadata["file32"]), ("aarch64", metadata["file64"])):
            candidate, = Path(work).glob(f"*-mpc-{arch}.zip")
            run(sys.executable, tools / "catalog_check.py", candidate, "--catalog",
                "--expect-id", PLUGIN_ID, "--expect-repo", args.repo)
            compare_payload(manual, candidate, binary)
            packages.append(candidate)
        args.out.mkdir(parents=True, exist_ok=True)
        sums = []
        for package in packages:
            target = args.out / package.name
            if package.resolve() != target.resolve():
                shutil.copyfile(package, target)
            sums.append(f"{hashlib.sha256(target.read_bytes()).hexdigest()}  {target.name}\n")
        (args.out / "SHA256SUMS").write_text("".join(sums))
        print("Verified both catalog packages against the manual download.")


if __name__ == "__main__":
    main()
