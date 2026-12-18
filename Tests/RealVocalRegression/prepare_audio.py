import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

from models import sha256


def prepare(data, downloads):
    source_list = json.loads((data / "sources.json").read_text())
    if source_list["schema"] != 1:
        raise ValueError("Unsupported sources schema")
    reference = json.loads((data / "reference.json").read_text())
    expected = reference["identity"]["audio"]
    inputs = source_list["sources"]
    fixtures = [item["fixture"] for item in inputs]
    if len(fixtures) != len(expected) or set(fixtures) != set(expected):
        raise ValueError("Sources must list each reference fixture exactly once")

    sources = {}
    for item in inputs:
        filename, fixture = item["filename"], item["fixture"]
        if any(Path(name).name != name or name in ("", ".", "..") for name in (filename, fixture)):
            raise ValueError("Source and fixture names must be basenames")
        source = downloads / filename
        if not source.is_file() or sha256(source) != item["sha256"]:
            raise ValueError(f"Missing original or SHA-256 mismatch: {source}")
        sources[fixture] = source

    audio = data / "audio"
    with tempfile.TemporaryDirectory(prefix=".prepare-", dir=data) as directory:
        work = Path(directory)
        for fixture, source in sources.items():
            target = work / fixture
            extensions = source.suffix.lower(), target.suffix.lower()
            if extensions == (".wav", ".flac"):
                subprocess.run([
                    "ffmpeg", "-nostdin", "-v", "error", "-i", str(source),
                    "-c:a", "flac", "-compression_level", "8", str(target),
                ], check=True)
            elif extensions == (".mp3", ".mp3"):
                shutil.copyfile(source, target)
            else:
                raise ValueError(f"Unsupported source/fixture format pair: {extensions}")
            if sha256(target) != expected[fixture]:
                raise ValueError(f"Prepared {fixture} does not match the reference hash; "
                                 "use the documented FFmpeg version")
        audio.mkdir(exist_ok=True)
        for fixture in fixtures:
            (work / fixture).replace(audio / fixture)
    return len(fixtures)


def main():
    parser = argparse.ArgumentParser(description="Verify originals and recreate the private audio fixtures")
    data = os.environ.get("OPENTUNE_REGRESSION_DATA")
    parser.add_argument("--data", type=Path, default=Path(data) if data else None)
    parser.add_argument("--downloads", type=Path, help="Directory with originals (default: data directory)")
    args = parser.parse_args()
    if args.data is None:
        parser.error("Set OPENTUNE_REGRESSION_DATA or pass --data")
    os.umask(0o077)
    count = prepare(args.data, args.downloads or args.data)
    print(f"Prepared and verified {count} audio fixtures against the existing reference")


if __name__ == "__main__":
    main()
