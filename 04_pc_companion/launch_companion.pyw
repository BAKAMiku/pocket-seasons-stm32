"""
桌面四季（Pocket Seasons）Windows 无黑框托盘启动入口（双击或 pythonw.exe 运行）。
"""

from __future__ import annotations

import sys
from pathlib import Path

ROOT_DIR = Path(__file__).resolve().parent
if str(ROOT_DIR) not in sys.path:
    sys.path.insert(0, str(ROOT_DIR))

from desktop_app.app import main

if __name__ == "__main__":
    sys.exit(main())
