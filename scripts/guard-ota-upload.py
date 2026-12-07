"""Reject an in-place USB partition change unless the migration was selected."""

import os
from pathlib import Path
import subprocess
import tempfile

Import("env")


def check_layout(target, source, env):
    port = env.subst("$UPLOAD_PORT")
    if not port:
        env.AutodetectUploadPort()
        port = env.subst("$UPLOAD_PORT")
    tool = Path(env.PioPlatform().get_package_dir("tool-esptoolpy")) / "esptool.py"
    command = [env.subst("$PYTHONEXE"), str(tool), "--chip", "esp32c3", "--port", port]
    expected = (Path(env.subst("$BUILD_DIR")) / "partitions.bin").read_bytes()
    with tempfile.TemporaryDirectory(prefix="mtb-layout-") as directory:
        current = Path(directory) / "partitions.bin"
        if subprocess.call(command + ["read_flash", "0x8000", "0x1000", str(current)]) != 0:
            return 1
        actual = current.read_bytes()

    if actual.startswith(expected) or actual == b"\xff" * len(actual):
        return 0
    if os.environ.get("MTB_GATE_MIGRATE_OTA") != "1":
        print("This gate has a different flash layout. Back up its files and config, "
              "then run make migrate-ota PORT=<gate serial path>.")
        return 1

    # The relocated LittleFS region overlaps the old filesystem. Settings NVS
    # and the current application's first slot are outside this erase range.
    return subprocess.call(command + ["erase_region", "0x2D0000", "0x120000"])


env.AddPreAction("upload", check_layout)
