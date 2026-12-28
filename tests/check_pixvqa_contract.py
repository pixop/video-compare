"""Check the files shared with the PixVQA frame worker."""
from pathlib import Path
import sys


def shared_files(root, headers):
    files = {path.name: path for path in (root / headers).glob("fipc*.hpp")}
    files["metric_inputs.hpp"] = root / headers / "metric_inputs.hpp"
    tests = root / "tests"
    files.update({path.name: path for path in (tests / "fixtures").glob("fipc*.golden")})
    files["hlg_pq.tsv"] = tests / "fixtures/hlg_pq.tsv"
    files["hlg_validation.hpp"] = tests / "hlg_validation.hpp"
    return files


if __name__ == "__main__":
    if len(sys.argv) != 2 or not sys.argv[1]:
        sys.exit("Set PIXVQA_SOURCE to a PixVQA checkout")
    player = shared_files(Path(__file__).resolve().parents[1], "third_party/pixvqa")
    worker = shared_files(Path(sys.argv[1]), "include/pixvqa")
    errors = []
    for name in sorted(player.keys() | worker.keys()):
        if name not in player or not player[name].is_file():
            errors.append(f"Missing in video-compare: {name}")
        elif name not in worker or not worker[name].is_file():
            errors.append(f"Missing in PixVQA: {name}")
        elif player[name].read_bytes() != worker[name].read_bytes():
            errors.append(f"Files differ: {player[name]} and {worker[name]}")
    if errors:
        sys.exit("\n".join(errors))
    print(f"PASS {len(player)} shared PixVQA files")
