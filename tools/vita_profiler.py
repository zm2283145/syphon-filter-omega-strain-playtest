"""Local, debug-only VitaDebugger name generation, capture retrieval and retail gate."""
import argparse
import ftplib
import json
from pathlib import Path
import re
import subprocess
import sys

LABEL = re.compile(
    r'\b(?:OMEGA_ZONE(?:_FINE)?|OMEGA_CPU_CAPTURE|OMEGA_CPU_MARK|VGL_LOCK)\s*\(\s*"([^"]*)"'
    r'|\bOMEGA_ZONE(?:_FINE)?_LAP\s*\(\s*[^,]+,\s*"([^"]*)"'
)
EXTRA_NAMES = {"input.frame", "thread.role", "thread.priority", "thread.run_clocks.raw"}


def names(root):
    found = set(EXTRA_NAMES)
    for path in sorted(Path(root).rglob("*")):
        if path.suffix not in {".cpp", ".hpp"}:
            continue
        for match in LABEL.finditer(path.read_text(encoding="utf-8")):
            name = next(value for value in match.groups() if value is not None)
            if not name or len(name) > 255 or not name.isascii() or any(ord(char) < 32 for char in name):
                raise ValueError(f"Unsupported profiler label in {path}")
            found.add(name)
    return sorted(found)


def generate(root, output):
    values = names(root)
    content = "#pragma once\ninline constexpr const char* capture_names[] = {\n"
    content += "".join(f"    {json.dumps(name)},\n" for name in values)
    content += "};\n"
    output = Path(output)
    output.parent.mkdir(parents=True, exist_ok=True)
    if not output.exists() or output.read_text(encoding="ascii") != content:
        output.write_text(content, encoding="ascii")


def validate_stats(stats):
    if not isinstance(stats, dict) or stats.get("complete") is not True or type(stats.get("wire_version")) is not int or stats["wire_version"] != 1:
        raise ValueError("Not a completed v1 capture")
    for name in ("pending", "dropped", "events_lost_to_sink", "producer_errors", "file_error", "snapshot_failures", "stream_result"):
        if type(stats.get(name)) is not int or stats[name] != 0:
            raise ValueError(f"Capture has loss/errors or missing statistics: {name}={stats.get(name)}")
    if type(stats.get("stream_state")) is not int or stats["stream_state"] != 3:
        raise ValueError("Capture writer was not cleanly closed")
    if type(stats.get("accepted")) is not int or type(stats.get("events_written")) is not int or stats["accepted"] <= 0 or stats["accepted"] != stats["events_written"]:
        raise ValueError("Accepted/written capture event counts do not match")
    if type(stats.get("bytes_written")) is not int or stats["bytes_written"] <= 0:
        raise ValueError("Missing capture byte count")


def fetch(host, port, output, debugger_root):
    output = Path(output).resolve()
    local = Path(__file__).resolve().parents[1] / "local"
    if not output.is_relative_to(local.resolve()):
        raise ValueError("Capture output must stay under local")
    decoder = Path(debugger_root) / "profiler" / "tools" / "vitaprofiler_trace.py"
    if not decoder.is_file():
        raise ValueError(f"VitaDebugger decoder not found: {decoder}")
    if output.exists() and any(output.iterdir()):
        raise ValueError("Capture output folder must be fresh or empty; existing files are never overwritten")
    output.mkdir(parents=True, exist_ok=True)
    with ftplib.FTP() as ftp:
        ftp.connect(host, port, timeout=20)
        ftp.login()
        ftp.cwd("ux0:/data/omega_strain/profiles")
        listing = []
        ftp.retrlines("LIST", listing.append)
        traces = [match.group(1) for line in listing
                  if (match := re.search(r"(?:^|\s)(cpu-[0-9]+\.vptrace)$", line))]
        if not traces:
            raise ValueError("No completed capture: use L + SELECT in the profiling VPK, wait for completion, then open VitaShell FTP")
        trace = max(traces, key=lambda value: int(value[4:-8]))
        stats_name = trace.removesuffix(".vptrace") + ".stats.json"
        stats_bytes = bytearray()
        ftp.retrbinary(f"RETR {stats_name}", stats_bytes.extend)
        stats = json.loads(stats_bytes)
        validate_stats(stats)
        destination = output / trace
        if destination.exists() or (output / stats_name).exists():
            raise ValueError("Capture already downloaded; choose a fresh output folder")
        partial = destination.with_suffix(".vptrace.partial")
        with partial.open("xb") as file:
            ftp.retrbinary(f"RETR {trace}", file.write)
        if partial.stat().st_size != stats["bytes_written"]:
            raise ValueError("Downloaded trace size differs from completed writer statistics")
    subprocess.run([sys.executable, "-B", str(decoder), "view", str(partial), "--events", "0"], check=True)
    subprocess.run([sys.executable, "-B", str(decoder), "chrome", str(partial), str(output / "cpu.perfetto.json")], check=True)
    (output / stats_name).write_bytes(stats_bytes)
    partial.rename(destination)
    print(f"Completed, loss-free trace: {destination}\nPerfetto timeline: {output / 'cpu.perfetto.json'}")


def retail_check(elf, nm, cache):
    text = Path(cache).read_text(encoding="utf-8")
    if not re.search(r"^OMEGA_VITA_DEBUG_PROFILER:BOOL=OFF$", text, re.MULTILINE):
        raise ValueError("Retail cache must explicitly disable OMEGA_VITA_DEBUG_PROFILER")
    symbols = subprocess.run([nm, "-C", str(elf)], check=True, capture_output=True, text=True).stdout
    if re.search(r"omega::cpu_capture::|\bvp_[A-Za-z_]\w*\b", symbols):
        raise ValueError("Retail ELF contains VitaDebugger capture symbols")
    print("Retail profiler gate: OFF; no VitaDebugger capture symbols")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    generate_args = commands.add_parser("names")
    generate_args.add_argument("--root", required=True, type=Path)
    generate_args.add_argument("--output", required=True, type=Path)
    fetch_args = commands.add_parser("fetch")
    fetch_args.add_argument("--vita-host", required=True)
    fetch_args.add_argument("--ftp-port", type=int, default=1337)
    fetch_args.add_argument("--debugger-root", required=True, type=Path)
    fetch_args.add_argument("--output", required=True, type=Path)
    retail_args = commands.add_parser("retail-check")
    retail_args.add_argument("--elf", required=True, type=Path)
    retail_args.add_argument("--nm", required=True)
    retail_args.add_argument("--cache", required=True, type=Path)
    args = parser.parse_args()
    try:
        if args.command == "names":
            generate(args.root, args.output)
        elif args.command == "fetch":
            fetch(args.vita_host, args.ftp_port, args.output, args.debugger_root)
        else:
            retail_check(args.elf, args.nm, args.cache)
    except (OSError, ValueError, ftplib.Error, subprocess.CalledProcessError) as error:
        parser.exit(1, f"Vita profiler: {error}\n")


if __name__ == "__main__":
    main()
