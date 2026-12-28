"""Per-run artifact directories: raw logs from both boards plus a summary."""

from __future__ import annotations

import json
import time
from pathlib import Path
from typing import Any, Dict

ROOT = Path(__file__).resolve().parents[2] / "artifacts" / "runs"


def new_run(name: str) -> Path:
    stamp = time.strftime("%Y%m%d_%H%M%S")
    path = ROOT / f"{stamp}_{name}"
    path.mkdir(parents=True, exist_ok=True)
    return path


def write_json(path: Path, data: Dict[str, Any]) -> None:
    path.write_text(json.dumps(data, indent=2, default=str), encoding="utf-8")
