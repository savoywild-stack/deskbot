"""Add the deskbot reminders to the official xiaozhi-esp32 v2.5.0 source."""
import json
import shutil
import sys
from pathlib import Path

here, src = Path(__file__).resolve().parent, Path(sys.argv[1])
NAME = "freenove-esp32s3-display-2.8-lcd"
board_file = next((src / "main/boards").rglob(NAME + ".cc"))
board = board_file.parent


def swap(path, old, new):
    text = path.read_text(encoding="utf-8")
    if text.count(old) != 1:
        sys.exit(f"{path}: expected exactly one '{old}', found {text.count(old)}")
    path.write_text(text.replace(old, new), encoding="utf-8")


for name in ("reminder.h", "reminder.cc"):
    shutil.copy(here / name, board / name)
swap(board_file, '#include "mcp_server.h"\n', '#include "mcp_server.h"\n#include "reminder.h"\n')
swap(board_file, "    void InitializeTools() {\n    }", "    void InitializeTools() {\n        Reminder::GetInstance().Start();\n    }")
# a long touch opens the Wi-Fi setup: make it harder to do by accident
swap(board_file, "press > 3000", "press > 8000")
# the official update would erase the reminders feature
swap(src / "main/application.cc", "if (ota_->HasNewVersion()) {", "if (false && ota_->HasNewVersion()) {")
cfg = board / "config.json"
data = json.loads(cfg.read_text(encoding="utf-8"))
data["builds"][0]["sdkconfig_append"] = ["CONFIG_LV_USE_BIDI=y"]   # right-to-left text
cfg.write_text(json.dumps(data, indent=4), encoding="utf-8")
print("board:", board.relative_to(src / "main/boards").as_posix())
