import hashlib
import io
import os
from pathlib import Path
import tempfile
from urllib.request import urlopen
from zipfile import ZipFile


CACHE = Path(os.environ.get("XDG_CACHE_HOME", Path.home() / ".cache")) / "opentune-regression"
MODELS = {
    "fcpe.onnx": (
        "https://raw.githubusercontent.com/KCKT0112/HachiTune/d68808c37dede264d80d2d1050dce27af34ad654/Resources/models/fcpe.onnx",
        "013b507acd406de122b61ee497300ac6be082511101bc2136b886e48d9737e5d", None,
    ),
    "hifigan.onnx": (
        "https://github.com/openvpi/vocoders/releases/download/pc-nsf-hifigan-44.1k-hop512-128bin-2025.02/pc_nsf_hifigan_44.1k_hop512_128bin_2025.02.oudep",
        "b297c0c790dbcfe6b2123d87cc20bf8718969f91ffa3170a198c8fb53686155d",
        "pc_nsf_hifigan_44.1k_hop512_128bin_2025.02.onnx",
    ),
}


def sha256(path):
    with path.open("rb") as f:
        h = hashlib.sha256()
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
        return h.hexdigest()


def verify(directory):
    result = {}
    for name, (_, expected, _) in MODELS.items():
        path = directory / name
        if not path.is_file() or sha256(path) != expected:
            raise ValueError(f"Missing or invalid model: {path}; run models.py")
        result[name] = expected
    return result


def download(directory):
    directory.mkdir(parents=True, exist_ok=True)
    for name, (url, expected, member) in MODELS.items():
        target = directory / name
        if target.exists() and sha256(target) == expected:
            continue
        with tempfile.TemporaryDirectory(dir=directory) as work:
            work = Path(work)
            with urlopen(url, timeout=90) as response:
                payload = response.read()
            if member:
                with ZipFile(io.BytesIO(payload)) as archive:
                    payload = archive.read(member)
            if hashlib.sha256(payload).hexdigest() != expected:
                raise ValueError(f"SHA-256 mismatch for {name}")
            (work / name).write_bytes(payload)
            (work / name).replace(target)
    return verify(directory)


if __name__ == "__main__":
    import argparse

    parser = argparse.ArgumentParser()
    parser.add_argument("--model-dir", type=Path, default=CACHE / "models")
    print(download(parser.parse_args().model_dir))
