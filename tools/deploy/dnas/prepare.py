"""Prepare a local DNASrep companion; does not build, start, deploy or change omega_server.

Only a pinned Git tree is exported. Captures/certificates stay in ignored local/ output.
Windows Git's text representations of symlinks are materialized from the Git tree.
"""
import argparse
import io
import json
from pathlib import Path, PurePosixPath
import re
import shutil
import subprocess
import tarfile

UPSTREAM = "https://gitlab.com/gh0stl1ne/DNASrep.git"
REVISION = "aa05e10c07d1c241e8324a0e563952bace0fe608"
HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]


def git(repo, *args):
    return subprocess.check_output(["git", "-C", str(repo), *args])


def write(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)


def prepare(source, out):
    out = out.resolve()
    local = (ROOT / "local").resolve()
    if not out.is_relative_to(local) or out == local:
        raise ValueError("Output must be a fresh subdirectory of this repo's ignored local/ folder")
    if out.exists():
        raise ValueError("Output already exists; choose a new folder (nothing is overwritten or deleted)")
    # Validate the requested tree before creating output, even for an existing checkout.
    if source is not None:
        source = source.resolve()
        resolved = git(source, "rev-parse", REVISION + "^{commit}").decode().strip()
        if resolved != REVISION:
            raise ValueError("Unexpected upstream commit")
    out.mkdir(parents=True)
    if source is None:
        source = out / "upstream"
        subprocess.run(["git", "clone", "--no-checkout", UPSTREAM, str(source)], check=True)
    data = git(source, "archive", "--format=tar", REVISION, "LICENSE", "README.md",
               "www/dnas/us-gw", "www/dnas/force_success.php", "etc/dnas")
    blobs, links = {}, {}
    with tarfile.open(fileobj=io.BytesIO(data)) as archive:
        for item in archive:
            name = PurePosixPath(item.name)
            if name.is_absolute() or ".." in name.parts:
                raise ValueError("Unsafe upstream archive path")
            if item.isfile():
                blobs[str(name)] = archive.extractfile(item).read()
            elif item.issym():
                # Endpoints are simple same-directory links to connect.php / others.php.
                target = PurePosixPath(item.linkname)
                if target.is_absolute() or len(target.parts) != 1:
                    raise ValueError("Unexpected upstream symlink")
                links[str(name)] = str(name.parent / target)
            elif not item.isdir():
                raise ValueError("Unexpected upstream archive member")
    for name, target in links.items():
        blobs[name] = blobs[target]
    force_name = "www/dnas/force_success.php"
    blobs[force_name] = blobs[force_name].replace(b"\r\n", b"\n")
    configured, replacements = re.subn(rb"(?m)^  \$force_success = 'fallback';$",
                                      b"  $force_success = 'off';", blobs[force_name])
    if replacements != 1:
        raise ValueError("Upstream force-success configuration changed")
    blobs[force_name] = configured
    context = out / "context"
    for name, content in blobs.items():
        if name.startswith("www/"):
            write(context / name, content)
    for name in ("cert-us.pem", "cert-us-key.pem", "ca-cert.pem"):
        write(out / "certs" / name, blobs["etc/dnas/" + name])
    adapter = ("Dockerfile", "apache.cfg", "entrypoint.sh", "prepare.py", "compose.yaml", "README.md", "install-azure.sh")
    for name in adapter:
        write(context / name, (HERE / name).read_bytes().replace(b"\r\n", b"\n"))
    offer = context / "source"
    write(offer / "LICENSE.txt", blobs["LICENSE"])
    write(offer / "README.md", blobs["README.md"])
    changes = (f"Upstream: {UPSTREAM}\nRevision: {REVISION}\n"
               "Local changes: force_success=off; endpoint symlinks materialized as PHP; US gateway only.\n"
               "Companion Apache/Docker adapters are included in source.tar.gz. Certificates are excluded.\n")
    write(offer / "CHANGES.txt", changes.encode())
    with tarfile.open(offer / "source.tar.gz", "w:gz") as archive:
        archive.add(context / "www", arcname="www")
        for name in adapter:
            archive.add(context / name, arcname="adapter/" + name)
        for name in ("LICENSE.txt", "README.md", "CHANGES.txt"):
            archive.add(offer / name, arcname=name)
    shutil.copyfile(HERE / "compose.yaml", out / "compose.yaml")
    manifest = {"upstream": UPSTREAM, "revision": REVISION, "region": "us",
                "force_success": "off", "runtime_validated": False,
                "certificate_note": "Upstream US certificate expires 2026-04-16; real PS2 acceptance unverified"}
    write(out / "manifest.json", (json.dumps(manifest, indent=2) + "\n").encode())
    print(f"Prepared {out}\nNothing started. See tools/deploy/dnas/README.md before testing.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source-checkout", type=Path, help="Optional existing DNASrep Git checkout")
    parser.add_argument("--out", type=Path, required=True, help="Fresh directory under this repo's local/")
    args = parser.parse_args()
    prepare(args.source_checkout, args.out)
