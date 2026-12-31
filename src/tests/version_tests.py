"""Check firmware release metadata."""
import json
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
header = (ROOT / "src/version.h").read_text()
version = re.search(r'STRING\[\] = "([^"]+)"', header).group(1)
major, minor, patch = map(int, version.split("."))
assert 0 <= major <= 99 and 0 <= minor <= 9 and 0 <= patch <= 9
assert int(re.search(r'USB_BCD = 0x([0-9A-Fa-f]+)', header).group(1), 16) == int(f"{major:02}{minor}{patch}", 16)
assert re.search(r'MSC_REVISION\[\] = "([^"]+)"', header).group(1) == f"{major}.{minor}{patch}"
assert json.loads((ROOT / "library.json").read_text())["version"] == version
assert f"version={version}\n" in (ROOT / "library.properties").read_text()
assert f"SuperFX3 Firmware v{version}" in (ROOT / "README.md").read_text()
assert f"project(superfx3 VERSION {version} LANGUAGES" in (ROOT / "CMakeLists.txt").read_text()
print(f"Firmware release {version}: PASS")
