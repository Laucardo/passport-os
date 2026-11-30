"""Build small, independently specified FLAC frames with known raw channel values."""
from pathlib import Path
import struct
import subprocess

SAMPLES = 64


def field(value, width):
    return format(value & ((1 << width) - 1), f"0{width}b") if width else ""


def checksum(data, width, polynomial):
    result = 0
    for byte in data:
        result ^= byte << (width - 8)
        for _ in range(8):
            top = result & (1 << (width - 1))
            result = (result << 1) & ((1 << width) - 1)
            if top:
                result ^= polynomial
    return result


def subframe(values, bits, predictor, parameters, wasted):
    if predictor == "fixed":
        coeffs, shift, code = [2, -1], 0, 10
    elif predictor == "narrow":
        coeffs, shift, code = [3, -1], 1, 33
    else:
        coeffs, shift, code = [16381, 3], 14, 33
    values = [x >> wasted for x in values]
    encoded = field(2 * code + wasted, 8) + ("1" if wasted else "")
    encoded += "".join(field(x, bits - wasted) for x in values[:2])
    if predictor != "fixed":
        precision = max(abs(c).bit_length() for c in coeffs) + 1
        encoded += field(precision - 1, 4) + field(shift, 5)
        encoded += "".join(field(c, precision) for c in coeffs)
    rice2 = max(parameters) >= 15
    encoded += field(int(rice2), 2) + field(1, 4)  # two Rice partitions
    for part, k in enumerate(parameters):
        encoded += field(k, 5 if rice2 else 4)
        for i in range(max(2, part * 32), (part + 1) * 32):
            predicted = (coeffs[0] * values[i - 1] + coeffs[1] * values[i - 2]) >> shift
            residual = values[i] - predicted
            unsigned = 2 * residual if residual >= 0 else -2 * residual - 1
            encoded += "0" * (unsigned >> k) + "1" + field(unsigned, k)
    return encoded


def make_frame(bits, assignment, predictor, parameters, wasted=False):
    channels = 1 if assignment == 0 else 2
    center = 1 << (bits - 2)
    left = [center + (i * 13) % 29 - 14 for i in range(SAMPLES)]
    right = [-center + (i * 7) % 23 - 11 for i in range(SAMPLES)]
    if wasted:
        left = [x & ~3 for x in left]
        right = [x & ~3 for x in right]
    difference = [l - r for l, r in zip(left, right)]
    midpoint = [(l + r) >> 1 for l, r in zip(left, right)]
    layouts = {0: [(left, bits)], 1: [(left, bits), (right, bits)],
               8: [(left, bits), (difference, bits + 1)], 9: [(difference, bits + 1), (right, bits)],
               10: [(midpoint, bits), (difference, bits + 1)]}
    payload = "".join(subframe(values, width, predictor, parameters, wasted)
                      for values, width in layouts[assignment])
    payload += "0" * (-len(payload) % 8)
    frame = bytes([0xff, 0xf8, 0x69, assignment << 4, 0, SAMPLES - 1])
    frame += bytes([checksum(frame, 8, 0x07)])
    frame += int(payload, 2).to_bytes(len(payload) // 8, "big")
    frame += checksum(frame, 16, 0x8005).to_bytes(2, "big")
    info = struct.pack(">HH", SAMPLES, SAMPLES) + bytes(6)
    info += ((44100 << 44) | ((channels - 1) << 41) | ((bits - 1) << 36) | SAMPLES).to_bytes(8, "big")
    track = b"fLaC\x80\x00\x00\x22" + info + bytes(16) + frame
    pcm = left if channels == 1 else [sample for pair in zip(left, right) for sample in pair]
    reference = b"".join(struct.pack("<i", sample << (32 - bits)) for sample in pcm)
    return track, reference


def check_frames(exe, directory):
    cases = [(8, 0, "fixed", (0, 2)), (12, 8, "narrow", (2, 0)), (16, 9, "fixed", (14, 0)),
             (16, 1, "narrow", (1, 5)), (20, 10, "wide", (20, 2)), (24, 9, "wide", (2, 30)),
             (24, 10, "narrow", (0, 4), True)]
    inputs = [(f"{bits}bit-ch{assignment}-{predictor}", *make_frame(bits, assignment, predictor, *options))
              for bits, assignment, predictor, *options in cases]
    # Corrupt only the CRC-8 (repair the surrounding frame CRC) to isolate each check.
    frame = bytearray(inputs[-1][1])
    frame[42 + 6] ^= 1
    frame[-2:] = checksum(frame[42:-2], 16, 0x8005).to_bytes(2, "big")
    inputs.append(("bad-header-crc", bytes(frame), b""))
    frame = bytearray(inputs[-2][1])
    frame[-1] ^= 1
    inputs.append(("bad-frame-crc", bytes(frame), b""))
    for name, track, reference in inputs:
        filename = name + ".flac"
        (Path(directory) / filename).write_bytes(track)
        (Path(directory) / "reference.pcm").write_bytes(reference)
        subprocess.run([str(exe), "--decoder", filename, "reference.pcm"], cwd=directory, check=True)
    print("FLAC Rice, Rice2, mono, stereo decorrelation, fixed/LPC, wasted bits, CRC and fragment boundaries passed")


def check_buffered_track(exe, directory):
    # Verbatim subframes give a short fixture larger than both HTTP FIFO sizes.
    block = 4096
    count = 5
    info = struct.pack(">HH", block, block) + bytes(6)
    info += ((44100 << 44) | (1 << 41) | (15 << 36) | (count * block)).to_bytes(8, "big")
    # An ID3 or FLAC metadata block can exceed the whole network FIFO. The
    # reserve for playback must be filled with data following this metadata.
    padding = 37 * 1024
    track = bytearray(b"fLaC\x00\x00\x00\x22" + info + bytes(16))
    track += b"\x81" + padding.to_bytes(3, "big") + bytes(padding)
    reference = bytearray()
    for number in range(count):
        left = [((number * block + i) * 7) % 16001 - 8000 for i in range(block)]
        right = [((number * block + i) * 11) % 7001 - 3500 for i in range(block)]
        header = bytes((0xff, 0xf8, 0xc9, 0x18, number))
        frame = header + bytes([checksum(header, 8, 0x07)])
        for samples in (left, right):
            frame += b"\x02" + struct.pack(f">{block}h", *samples)
        track += frame + checksum(frame, 16, 0x8005).to_bytes(2, "big")
        reference += b"".join(struct.pack("<h", sample) for pair in zip(left, right) for sample in pair)
    (directory / "buffered.flac").write_bytes(track)
    (directory / "buffered.pcm").write_bytes(reference)
    subprocess.run([str(exe), "--buffered", "buffered.flac", "buffered.pcm"], cwd=directory, check=True)
