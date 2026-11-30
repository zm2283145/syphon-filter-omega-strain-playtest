"""Build a pinned, locally patched Go DNAS companion into ignored local/ storage."""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import tarfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
UPSTREAM = "https://github.com/NoTjugotre/dnasrep-go.git"
REVISION = "cd277e9a8e9d27a7f4f53efd3e498af17dda020f"


def run(*args, cwd=None, env=None):
    subprocess.run(args, cwd=cwd, env=env, check=True)


def prepare(out, source):
    out = out.resolve()
    local = (ROOT / "local").resolve()
    if not out.is_relative_to(local) or out == local or out.exists():
        raise ValueError("Choose a fresh output directory under this repository's ignored local/")
    patch = HERE / "hardening.patch"
    if not patch.is_file():
        raise ValueError("The reviewed hardening patch is required")
    out.mkdir(parents=True)
    checkout = out / "source"
    run("git", "clone", "--no-checkout", str(source.resolve()) if source else UPSTREAM, str(checkout))
    run("git", "checkout", "--detach", REVISION, cwd=checkout)
    run("git", "apply", "--check", str(patch), cwd=checkout)
    run("git", "apply", str(patch), cwd=checkout)
    run("go", "test", "-timeout", "90s", "./...", cwd=checkout)
    bundle = out / "bundle"
    bundle.mkdir()
    env = dict(os.environ, GOOS="linux", GOARCH="amd64", CGO_ENABLED="0")
    run("go", "build", "-trimpath", "-o", str(bundle / "dnasrep"), ".", cwd=checkout, env=env)
    shutil.copytree(checkout / "gate/us-gw", bundle / "gate/us-gw")
    (bundle / "certs").mkdir()
    for name in ("cert-us.pem", "cert-us-key.pem", "ca-cert.pem"):
        shutil.copyfile(checkout / "certs" / name, bundle / "certs" / name)
    shutil.copyfile(checkout / "LICENSE", bundle / "LICENSE.txt")
    shutil.copyfile(checkout / "README.md", bundle / "UPSTREAM_README.md")
    (bundle / "manifest.json").write_text(json.dumps({"upstream": UPSTREAM, "revision": REVISION,
        "local_patch": "hardening.patch", "region": "us", "dns": "disabled", "force_success": "off"}, indent=2) + "\n")
    with tarfile.open(out / "omega_dnas_go.tar.gz", "w:gz") as archive:
        for item in sorted(bundle.iterdir()):
            archive.add(item, arcname=item.name)
    print(f"Prepared {out / 'omega_dnas_go.tar.gz'}; nothing deployed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--source-checkout", type=Path)
    args = parser.parse_args()
    prepare(args.out, args.source_checkout)
