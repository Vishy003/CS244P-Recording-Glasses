#!/usr/bin/env python3
"""Check MJPEG .avi recordings copied from the glasses' microSD card.

Usage: python scripts/check_recording.py E:/recordings/REC_00002.avi [--frame out.jpg]
Pass a folder to check every .avi in it. Exit code 1 if any file is invalid.
"""
import argparse
import struct
import sys
from pathlib import Path


def check(path, frame_out=None):
    data = path.read_bytes()
    problems = []
    if data[:4] != b'RIFF' or data[8:12] != b'AVI ':
        return [f'not an AVI file'], {}
    riff_size = struct.unpack_from('<I', data, 4)[0]
    if riff_size + 8 != len(data):
        problems.append(f'RIFF size {riff_size + 8} != file size {len(data)}')
    us_per_frame, _, _, flags, total_frames = struct.unpack_from('<5I', data, 32)
    width, height = struct.unpack_from('<2I', data, 64)
    if data[212:216] != b'LIST' or data[220:224] != b'movi':
        return problems + ['movi list missing'], {}
    movi_end = 220 + struct.unpack_from('<I', data, 216)[0]
    # Walk chunks after movi (optional JUNK, then idx1).
    pos, index = movi_end, None
    while pos + 8 <= len(data):
        fourcc, size = data[pos:pos + 4], struct.unpack_from('<I', data, pos + 4)[0]
        if fourcc == b'idx1':
            index = data[pos + 8:pos + 8 + size]
        pos += 8 + size + (size & 1)
    if index is None:
        return problems + ['idx1 index missing'], {}
    frames = 0
    for i in range(0, len(index), 16):
        tag, _, offset, size = struct.unpack_from('<4s3I', index, i)
        chunk = 220 + offset
        if tag != b'00dc' or data[chunk:chunk + 4] != b'00dc':
            problems.append(f'frame {frames}: index points at a non-frame chunk')
            break
        jpeg = data[chunk + 8:chunk + 8 + size]
        if jpeg[:2] != b'\xff\xd8' or b'\xff\xd9' not in jpeg[-16:]:
            problems.append(f'frame {frames}: not a complete JPEG')
        if frames == 0 and frame_out:
            Path(frame_out).write_bytes(jpeg)
        frames += 1
    if frames != total_frames:
        problems.append(f'header says {total_frames} frames, index has {frames}')
    fps = 1e6 / us_per_frame if us_per_frame else 0
    return problems, {'frames': frames, 'size': f'{width}x{height}', 'fps': round(fps, 1),
                      'seconds': round(frames / fps, 1) if fps else 0,
                      'repaired': movi_end + 8 <= len(data) and data[movi_end:movi_end + 4] == b'JUNK'}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('path', type=Path)
    parser.add_argument('--frame', help='write the first frame of a single file to this .jpg')
    args = parser.parse_args()
    files = sorted(args.path.glob('*.avi')) if args.path.is_dir() else [args.path]
    if not files:
        raise SystemExit('No .avi files found.')
    bad = 0
    for f in files:
        problems, info = check(f, args.frame if len(files) == 1 else None)
        if problems:
            bad += 1
            print(f'FAIL {f.name}: ' + '; '.join(problems))
        else:
            print(f"OK   {f.name}: {info['frames']} frames, {info['size']}, {info['fps']} fps, "
                  f"{info['seconds']} s{' (recovered after interruption)' if info['repaired'] else ''}")
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
