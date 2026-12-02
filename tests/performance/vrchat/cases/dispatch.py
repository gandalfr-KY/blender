"""Blender script entrypoint. Arguments after -- are owned by the harness."""

import argparse
import importlib
import json
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from cases.base import dispatch_case
from harness.config import CASES, STRESS_CASE, CaseSpec


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--spec", type=Path, required=True)
    args = parser.parse_args(sys.argv[sys.argv.index("--") + 1:])
    spec = CaseSpec(**json.loads(args.spec.read_text(encoding="utf-8")))
    if spec.case not in (*CASES, STRESS_CASE):
        parser.error(f"Unknown case {spec.case}")
    callback = importlib.import_module(f"cases.{spec.case}").run
    dispatch_case(spec, callback)


if __name__ == "__main__":
    main()
