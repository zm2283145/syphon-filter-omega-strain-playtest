"""One systemd socket-activated request; fixed service/actions, no shell or supplied paths."""
import subprocess
import sys

action = sys.stdin.buffer.readline(32)
if action not in (b"status\n", b"start\n", b"stop\n", b"restart\n"):
    print("error: unsupported DNAS action", flush=True)
    raise SystemExit(2)
action = action.decode("ascii").strip()
try:
    if action == "status":
        result = subprocess.run(["/usr/bin/systemctl", "show", "omega_dnas.service",
                                 "--property=ActiveState", "--value"],
                                capture_output=True, text=True, timeout=3, check=True)
        state = result.stdout.strip()
        print({"active": "running", "inactive": "stopped", "failed": "stopped (failed)",
               "activating": "starting", "deactivating": "stopping"}.get(state, "unavailable"), flush=True)
    else:
        subprocess.run(["/usr/bin/systemctl", "--no-block", action, "omega_dnas.service"],
                       capture_output=True, timeout=3, check=True)
        print(action + " requested", flush=True)
except (OSError, subprocess.SubprocessError):
    print("error: DNAS service operation failed", flush=True)
    raise SystemExit(1)
