"""Backport Espressif's multipart boundary limit to the pinned Arduino core."""

from pathlib import Path
import json
import os
import tempfile

Import("env")

package = Path(env.PioPlatform().get_package_dir("framework-arduinoespressif32"))
version = json.loads((package / "package.json").read_text())["version"]
if not version.startswith("3.20017."):
    raise RuntimeError("Recheck the WebServer multipart backport for this Arduino version")

parser = package / "libraries" / "WebServer" / "src" / "Parsing.cpp"
entry = "bool WebServer::_parseForm(WiFiClient& client, String boundary, uint32_t len){\n"
guard = (
    "  // Backport of GHSA-8cmm-3887-r32j (RFC 2046 limits boundary length to 70).\n"
    "  if (boundary.length() == 0 || boundary.length() > 70) return false;\n"
)
source = parser.read_text()
if source.count(entry) != 1:
    raise RuntimeError("Could not locate the pinned WebServer multipart parser")
if entry + guard not in source:
    with tempfile.NamedTemporaryFile(mode="w", dir=parser.parent, delete=False) as staged:
        staged.write(source.replace(entry, entry + guard, 1))
    os.chmod(staged.name, parser.stat().st_mode & 0o777)
    os.replace(staged.name, parser)
