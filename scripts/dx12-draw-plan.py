"""Read a ProjectBunny F8 manifest and identify draw passes for one IB range."""

import argparse
from importlib import import_module
import json
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture", type=Path)
    parser.add_argument("--ib", required=True)
    parser.add_argument("--first-index", type=int, required=True)
    parser.add_argument("--index-count", type=int, required=True)
    parser.add_argument("--slot", type=int, default=3)
    parser.add_argument("--trace", type=Path, help="Optional resource trace JSON with the same capture window")
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    events = json.loads(args.trace.read_text(encoding="utf-8-sig")) if args.trace else []
    if isinstance(events, dict):
        events = events["events"]
    mcp = import_module("dx12-mcp")
    result = mcp.build_draw_plan(args.capture.resolve(), args.ib, args.first_index, args.index_count, args.slot, events)
    if not result["passes"]:
        parser.exit(1, "No captured indexed draw matched the IB and range.\n")
    text = json.dumps(result, ensure_ascii=False, indent=2) + "\n"
    if args.output:
        args.output.write_text(text, encoding="utf-8")
    else:
        print(text, end="")


if __name__ == "__main__":
    main()
