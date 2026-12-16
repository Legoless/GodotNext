"""Reproduce shutdown with idle workers and a deferred low-priority task."""

import argparse
import os
import subprocess
import tempfile
from pathlib import Path

SCRIPT = """extends SceneTree

func _initialize() -> void:
	var evidence := FileAccess.open("res://drained", FileAccess.WRITE)
	var mark := func() -> void:
		evidence.store_8(42)
		evidence.close()
	# Only one low-priority slot. Keep it occupied while the other workers
	# enter shutdown, so the second task must be promoted from the queue.
	WorkerThreadPool.add_task(Callable(OS, "delay_msec").bind(350))
	WorkerThreadPool.add_task(mark)
	quit()
"""


def check(godot: Path, workers: int) -> None:
    with tempfile.TemporaryDirectory(prefix="nextgeo-worker-exit-") as work:
        root = Path(work)
        (root / "project.godot").write_text(
            'config_version=5\n[application]\nconfig/name="Worker exit"\n'
            f"[threading]\nworker_pool/max_threads={workers}\nworker_pool/low_priority_thread_ratio={1 / workers}\n",
            encoding="utf-8",
        )
        (root / "queue.gd").write_text(SCRIPT, encoding="utf-8")
        command = [str(godot), "--headless", "--path", work, "--script", "res://queue.gd"]
        env = dict(os.environ, HOME=work, CFFIXED_USER_HOME=work, XDG_DATA_HOME=work, XDG_CONFIG_HOME=work)
        try:
            result = subprocess.run(command, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=10)
        except subprocess.TimeoutExpired as exc:
            drained = (root / "drained").read_bytes() == b"*" if (root / "drained").exists() else False
            raise RuntimeError(f"Shutdown timed out with {workers} workers (last task ran={drained})") from exc
        if result.returncode or b"ERROR:" in result.stdout or (root / "drained").read_bytes() != b"*":
            raise RuntimeError(f"Shutdown failed with {workers} workers\n{result.stdout.decode(errors='replace')}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--godot", required=True, type=Path)
    args = parser.parse_args()
    for count in (2, 4, 8):
        check(args.godot.resolve(), count)
    print("Worker shutdown passed for 2, 4 and 8 threads")
