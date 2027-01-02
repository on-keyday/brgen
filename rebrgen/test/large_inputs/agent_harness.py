#!/usr/bin/env python3
"""Make the large inputs of example/agent_harness/runner_protocol_message.bgn.

They are hundreds of KB to MB each, so they are not kept in the repository: run
this (from rebrgen/) before unictest runs the inputs of test/inputs_agent_harness.json,
whose entries name this script in "generated_by". The encoders are written by hand
from the .bgn (no generated code, no AST), big-endian, and the output is the same
for the same version of this script (fixed seeds).

    python test/large_inputs/agent_harness.py [--out-dir <dir>] [--inputs-json <path>]

--inputs-json writes the entries of the inputs (to put in test/inputs_agent_harness.json).
"""
import argparse
import json
import os
import random
import struct

SRC = "$WORK_DIR/../example/agent_harness/runner_protocol_message.bgn"


def u8(v): return struct.pack(">B", v)
def u16(v): return struct.pack(">H", v)
def u32(v): return struct.pack(">I", v)
def u64(v): return struct.pack(">Q", v)


def text(rng, n):
    # printable ASCII with newlines, like a diff or a log
    alphabet = b"abcdefghijklmnopqrstuvwxyz0123456789 .,:;()[]{}<>=+-*/_\n"
    return bytes(alphabet[x % len(alphabet)] for x in rng.randbytes(n))


def git_text_body(rng, n, truncated=1):
    # len :u64, text :[len]u8, truncated :u1, reserved :u7
    return u64(n) + text(rng, n) + u8(truncated << 7)


def transcript_message(rng, text_len, name_len=None):
    # role :TranscriptRole(u8, 0..4), name_len :u16, name, time_ns :u64, size :u64, text_len :u32, text
    name_len = rng.randint(0, 24) if name_len is None else name_len
    return (u8(rng.randint(0, 4)) + u16(name_len) + text(rng, name_len) + u64(rng.getrandbits(64))
            + u64(text_len) + u32(text_len) + text(rng, text_len))


def transcript_messages_body(rng, count):
    # agent_len :u8, agent, session_len :u16, session, truncated :u1, reserved :u7, total_size :u64,
    # count :u32, messages :[count]TranscriptMessage
    msgs = []
    for i in range(count):
        if i == 0:
            n = 0                       # an empty text
        elif i == count // 2:
            n = 65536                   # one long text, wider than u16
        else:
            n = rng.randint(1, 512)
        msgs.append(transcript_message(rng, n))
    session = text(rng, 65535)          # the largest u16 length
    body = b"".join(msgs)
    return (u8(255) + text(rng, 255) + u16(len(session)) + session + u8(0) + u64(len(body))
            + u32(count) + body)


def file_entry(rng, name_len):
    # name_len :u16, name, size :u64, mode :u32, is_dir :u1, reserved :u7
    return u16(name_len) + text(rng, name_len) + u64(rng.getrandbits(64)) + u32(rng.getrandbits(32)) + u8(rng.randint(0, 1) << 7)


def file_listing(rng, count):
    # count :u32, entries :[count]FileEntry
    entries = [file_entry(rng, 65535 if i == count - 1 else rng.randint(0, 40)) for i in range(count)]
    return u32(count) + b"".join(entries)


def exec_tap_data(rng, n):
    # channel :ExecTapChannel(u8, 0..2), stream_offset :u64, truncated_bytes :u32, data_len :u32, data
    data = bytes(range(256)) * (n // 256) + rng.randbytes(n % 256)
    return u8(1) + u64(0xFFFFFFFFFFFFFFFF) + u32(0) + u32(n) + data


def git_commit(rng, subject_len=None):
    # sha_len :u8, sha, author_len :u16, author, when :u64, subject_len :u16, subject
    subject_len = rng.randint(0, 72) if subject_len is None else subject_len
    a = rng.randint(1, 40)
    return u8(40) + text(rng, 40) + u16(a) + text(rng, a) + u64(rng.getrandbits(64)) + u16(subject_len) + text(rng, subject_len)


def git_log_body(rng, count):
    # count :u32, commits :[count]GitCommit, truncated :u1, reserved :u7
    commits = [git_commit(rng, 65535 if i == 0 else None) for i in range(count)]
    return u32(count) + b"".join(commits) + u8(0x80)


CASES = [
    # name, format, make(rng), failure
    ("large_git_text_4m", "GitTextBody", lambda r: git_text_body(r, 4 << 20), False),
    ("large_git_text_4m_cut", "GitTextBody", lambda r: git_text_body(r, 4 << 20)[:-2], True),
    ("large_transcript_4000", "TranscriptMessagesBody", lambda r: transcript_messages_body(r, 4000), False),
    ("large_file_listing_30000", "FileListing", lambda r: file_listing(r, 30000), False),
    ("large_exec_tap_data_2m", "ExecTapData", lambda r: exec_tap_data(r, 2 << 20), False),
    ("large_git_log_10000", "GitLogBody", lambda r: git_log_body(r, 10000), False),
]


# where unictest finds them: rebrgen/save/large_inputs/agent_harness
REL_DIR = "$WORK_DIR/save/large_inputs/agent_harness"
OUT_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "save", "large_inputs", "agent_harness")
SCRIPT = "test/large_inputs/agent_harness.py"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out-dir", default=OUT_DIR)
    ap.add_argument("--inputs-json")
    a = ap.parse_args()
    os.makedirs(a.out_dir, exist_ok=True)
    inputs = []
    for name, fmt, make, fail in CASES:
        data = make(random.Random(name))
        path = os.path.join(a.out_dir, name + ".bin")
        with open(path, "wb") as f:
            f.write(data)
        print(f"{name}: {fmt} {len(data)} bytes")
        inputs.append({"name": f"rpm_{name}", "binary": f"{REL_DIR}/{name}.bin", "format_name": fmt,
                       "source": SRC, "failure_case": fail, "hex": False, "generated_by": SCRIPT})
    if a.inputs_json:
        with open(a.inputs_json, "w") as f:
            json.dump(inputs, f, indent=4)


if __name__ == "__main__":
    main()
