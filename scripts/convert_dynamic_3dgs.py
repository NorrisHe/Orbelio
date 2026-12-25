"""Convert a Dynamic 3D Gaussians params.npz to a tracked Orbelio sequence."""

import argparse
from contextlib import ExitStack
import json
import math
from pathlib import Path
from tempfile import TemporaryDirectory
import zipfile

import numpy as np


SH_DC = 0.28209479177387814
COORDINATE_LIMIT = 1e10
LOG_SCALE_LIMIT = 40.0
MIN_QUATERNION_NORM = 1e-6
MAX_GAUSSIANS = 8_000_000
PLY_FIELDS = (
    "x", "y", "z", "scale_0", "scale_1", "scale_2",
    "rot_0", "rot_1", "rot_2", "rot_3",
    "opacity", "f_dc_0", "f_dc_1", "f_dc_2",
)


class ArrayStream:
    def __init__(self, archive, stack, name):
        member = name + ".npy"
        info = archive.getinfo(member)
        if archive.namelist().count(member) != 1:
            raise ValueError(f"Duplicate array {name}")
        self.stream = stack.enter_context(archive.open(info))
        version = np.lib.format.read_magic(self.stream)
        readers = {
            (1, 0): np.lib.format.read_array_header_1_0,
            (2, 0): np.lib.format.read_array_header_2_0,
            (3, 0): np.lib.format.read_array_header_2_0,
        }
        if version not in readers:
            raise ValueError(f"Unsupported NPY version for {name}: {version}")
        self.shape, fortran, self.dtype = readers[version](self.stream)
        if (fortran and len(self.shape) != 1) or self.dtype.kind != "f" or self.dtype.itemsize not in (4, 8):
            raise ValueError(f"{name} must be a C-order float32 or float64 array")
        if self.stream.tell() + math.prod(self.shape) * self.dtype.itemsize != info.file_size:
            raise ValueError(f"Unexpected payload size for {name}")

    def read(self, shape):
        elements = math.prod(shape)
        size = elements * self.dtype.itemsize
        data = self.stream.read(size)
        if len(data) != size:
            raise ValueError("Truncated array payload")
        with np.errstate(over="ignore", invalid="ignore"):
            result = np.frombuffer(data, dtype=self.dtype).astype("<f4", copy=False).reshape(shape)
        if not np.isfinite(result).all():
            raise ValueError("Gaussian parameters must be finite float32 values")
        return result


def sequence_manifest(frame_count, points, fps):
    if not 1 <= frame_count <= 100_000 or not 1 <= points <= MAX_GAUSSIANS:
        raise ValueError("Frame or Gaussian count is out of range")
    duration = frame_count / fps
    if not math.isfinite(duration):
        raise ValueError("FPS produces a non-finite duration")
    timestamps = [index / fps for index in range(frame_count)]
    if any(timestamps[i] <= timestamps[i - 1] for i in range(1, frame_count)) or duration <= timestamps[-1]:
        raise ValueError("FPS produces non-monotonic frame timestamps")
    data = {
        "schema": "orbelio.ply-sequence",
        "version": 1,
        "trackedGaussians": points,
        "endTimeSeconds": duration,
        "frames": [
            {"path": f"frame-{index:05d}.ply", "timestampSeconds": timestamps[index]}
            for index in range(frame_count)
        ],
    }
    encoded = json.dumps(data, separators=(",", ":"), allow_nan=False).encode("utf-8")
    if len(encoded) > 4 * 1024 * 1024:
        raise ValueError("Sequence manifest exceeds Orbelio's 4 MiB limit")
    return data["frames"], encoded


def write_opening_camera(directory):
    # The upstream viewer starts inside the capture rig at init_camera() in visualize.py.
    width, height = 640, 360
    focal = 0.82 * width
    camera = {
        "schema": "orbelio.camera",
        "version": 2,
        "coordinates": "right/down/forward camera axes; world up is -Y",
        "fovAxis": "calibrated intrinsics",
        "viewportPixels": [width, height],
        "mode": "orbit",
        "target": [0, -1.3, 0],
        "distance": 2.4,
        "yawDegrees": 180,
        "pitchDegrees": 0,
        "rollDegrees": 0,
        "verticalFieldOfViewDegrees": math.degrees(2 * math.atan(height / (2 * focal))),
        "sceneRadius": 1,
        "projection": {
            "model": "pinhole",
            "orthographicSpan": 2.5,
            "nearClip": 0.01,
            "farClip": 100,
            "fx": focal,
            "fy": focal,
            "cx": width / 2,
            "cy": height / 2,
        },
    }
    (directory / "scene.gsseq.camera.json").write_text(json.dumps(camera, indent=2) + "\n", encoding="utf-8")


def write_frames(archive, stack, directory, fps):
    positions = ArrayStream(archive, stack, "means3D")
    colors = ArrayStream(archive, stack, "rgb_colors")
    rotations = ArrayStream(archive, stack, "unnorm_rotations")
    scales = ArrayStream(archive, stack, "log_scales")
    opacities = ArrayStream(archive, stack, "logit_opacities")
    if len(positions.shape) != 3 or positions.shape[2] != 3:
        raise ValueError("means3D must have shape (frames, points, 3)")
    frame_count, points, _ = positions.shape
    if (colors.shape != positions.shape or rotations.shape != (frame_count, points, 4)
            or scales.shape != (points, 3) or opacities.shape not in ((points,), (points, 1))):
        raise ValueError("Dynamic 3D Gaussians array shapes disagree")
    frames, manifest = sequence_manifest(frame_count, points, fps)
    header = (
        "ply\nformat binary_little_endian 1.0\ncomment orbelio precomputed_rgb\n"
        f"element vertex {points}\n"
        + "".join(f"property float {field}\n" for field in PLY_FIELDS)
        + "end_header\n"
    ).encode("ascii")
    records = np.empty((points, len(PLY_FIELDS)), dtype="<f4")
    scales_data = scales.read((points, 3))
    if np.any(np.abs(scales_data) > LOG_SCALE_LIMIT):
        raise ValueError("log_scales exceeds Orbelio's supported range")
    opacities_data = opacities.read((points,))
    if np.any(np.abs(opacities_data) > COORDINATE_LIMIT):
        raise ValueError("logit_opacities exceeds Orbelio's supported range")
    records[:, 3:6] = scales_data
    records[:, 10] = opacities_data
    for frame in frames:
        pos_data = positions.read((points, 3))
        if np.any(np.abs(pos_data) > COORDINATE_LIMIT):
            raise ValueError(f"means3D exceeds Orbelio's supported range in {frame['path']}")
        records[:, :3] = pos_data
        rotation = rotations.read((points, 4))
        norms = np.linalg.norm(rotation.astype(np.float64), axis=1)
        if np.any(~np.isfinite(norms)) or np.any(norms <= MIN_QUATERNION_NORM):
            raise ValueError(f"Degenerate quaternion in {frame['path']}")
        records[:, 6:10] = rotation / norms[:, None]
        with np.errstate(over="ignore"):
            records[:, 11:] = (colors.read((points, 3)) - 0.5) / SH_DC
        if not np.isfinite(records[:, 11:]).all() or np.any(np.abs(records[:, 11:]) > COORDINATE_LIMIT):
            raise ValueError(f"RGB is outside the supported coefficient range in {frame['path']}")
        with (directory / frame["path"]).open("wb") as output:
            output.write(header)
            records.tofile(output)
    (directory / "scene.gsseq").write_bytes(manifest)


def convert(source, destination, fps):
    if not math.isfinite(fps) or fps <= 0:
        raise ValueError("FPS must be finite and positive")
    if destination.exists():
        raise FileExistsError(destination)
    destination.parent.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(prefix=".dynamic-3dgs-", dir=destination.parent) as scratch:
        directory = Path(scratch) / "sequence"
        directory.mkdir()
        with zipfile.ZipFile(source) as archive, ExitStack() as stack:
            write_frames(archive, stack, directory, fps)
        write_opening_camera(directory)
        directory.rename(destination)
    return destination / "scene.gsseq"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("params", type=Path, help="Official Dynamic 3D Gaussians params.npz")
    parser.add_argument("destination", type=Path, help="New output directory")
    parser.add_argument("--fps", type=float, default=20, help="Playback sample rate (default: 20)")
    args = parser.parse_args()
    try:
        print(convert(args.params, args.destination, args.fps))
    except (OSError, KeyError, ValueError, zipfile.BadZipFile) as error:
        parser.exit(1, f"Conversion failed: {error}\n")


if __name__ == "__main__":
    main()
