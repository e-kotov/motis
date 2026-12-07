#!/usr/bin/env bash
# Link launcher (CMake RULE_LAUNCH_LINK):
#   link_last.sh ARCHIVE... -- <link command>
# Moves each ARCHIVE (by file name) from where CMake put it to the end of the
# link line, in the given order, followed by every other archive of the line
# again for the moved archives' own references. Symbols the executable's
# objects and the earlier archives use are thus resolved, as without the moved
# archives, from the archives that come first; the moved archives' copies of
# shared template code are not chosen for them.
#
# Response files (@FILE arguments, as Ninja writes with
# CMAKE_NINJA_FORCE_RESPONSE_FILE or for long lines) are parsed with GNU
# libiberty (buildargv/expandargv) rules and rewritten atomically in place so
# command lines never expand onto argv or hit ARG_MAX. Each ARCHIVE must occur
# exactly once across the link line and its response files, or the link fails
# closed without modifying any response file.
#
# Optional resolved archive-order recording:
#   MOTIS_LINK_LAST_RECORD_ORDER=<file>  write one .a archive per line
#   MOTIS_LINK_LAST_RECORD_DIR=<dir>     write <dir>/<target>.archive-order.txt
set -euo pipefail

if ! command -v python3 >/dev/null 2>&1; then
  echo "link_last.sh: python3 is required but not found in PATH" >&2
  exit 1
fi

exec python3 -I -c '
from __future__ import annotations

import os
import sys
import tempfile

MAX_RSP_DEPTH = 16
ASCII_WS = frozenset(" \t\n\r\v\f")
QUOTE_TRIGGERS = ASCII_WS | frozenset("\"\x27\\")


class LinkLastError(Exception):
    pass


def parse_libiberty_rsp(text: str, source: str) -> list[str]:
    """Parse response-file text with GNU libiberty buildargv rules, fail closed."""
    tokens: list[str] = []
    buf: list[str] = []
    in_token = False
    squote = False
    dquote = False
    bsquote = False

    for ch in text:
        if bsquote:
            buf.append(ch)
            bsquote = False
            in_token = True
        elif ch == "\\":
            bsquote = True
            in_token = True
        elif squote:
            if ch == "\x27":
                squote = False
            else:
                buf.append(ch)
        elif dquote:
            if ch == "\"":
                dquote = False
            else:
                buf.append(ch)
        else:
            if ch in ASCII_WS:
                if in_token:
                    tokens.append("".join(buf))
                    buf.clear()
                    in_token = False
            elif ch == "\x27":
                squote = True
                in_token = True
            elif ch == "\"":
                dquote = True
                in_token = True
            else:
                buf.append(ch)
                in_token = True

    if bsquote:
        raise LinkLastError(f"{source}: trailing unescaped backslash at EOF")
    if squote:
        raise LinkLastError(f"{source}: unclosed single quote")
    if dquote:
        raise LinkLastError(f"{source}: unclosed double quote")
    if in_token:
        tokens.append("".join(buf))
    return tokens


def quote_libiberty_token(tok: str) -> str:
    """Format a token safely for GNU libiberty buildargv."""
    if tok == "" or any(ch in QUOTE_TRIGGERS for ch in tok):
        escaped = tok.replace("\\", "\\\\").replace("\"", "\\\"")
        return f"\"{escaped}\""
    return tok


def is_response_file_ref(tok: str) -> bool:
    if not tok.startswith("@") or len(tok) == 1:
        return False
    path = tok[1:]
    if os.path.isdir(path):
        raise LinkLastError(f"response file is a directory: {path}")
    if os.path.lexists(path):
        return True
    if path.endswith(".rsp"):
        raise LinkLastError(f"response file does not exist: {path}")
    return False


def read_rsp_recursive(
    path: str,
    stack: tuple[str, ...],
    seen_all_rsp_realpaths: set[str],
) -> list[str]:
    if len(stack) >= MAX_RSP_DEPTH:
        raise LinkLastError(
            f"response file nesting depth exceeded ({MAX_RSP_DEPTH}): {path}"
        )
    if os.path.isdir(path):
        raise LinkLastError(f"response file is a directory: {path}")
    if not os.path.isfile(path):
        raise LinkLastError(f"response file is not a readable regular file: {path}")
    real = os.path.realpath(path)
    if real in stack:
        raise LinkLastError(f"response file cycle detected: {path}")
    if real in seen_all_rsp_realpaths:
        raise LinkLastError(f"overlapping response file reference: {path}")
    seen_all_rsp_realpaths.add(real)
    try:
        with open(path, "r", encoding="utf-8", errors="surrogateescape") as f:
            text = f.read()
    except OSError as exc:
        raise LinkLastError(f"cannot read response file {path}: {exc}") from exc

    raw_tokens = parse_libiberty_rsp(text, path)
    out: list[str] = []
    next_stack = stack + (real,)
    for tok in raw_tokens:
        if is_response_file_ref(tok):
            out.extend(
                read_rsp_recursive(tok[1:], next_stack, seen_all_rsp_realpaths)
            )
        else:
            out.append(tok)
    return out


def atomic_write_text(path: str, content: str, prefix: str) -> None:
    if os.path.isdir(path):
        raise LinkLastError(f"cannot write to directory: {path}")
    abs_path = os.path.abspath(path)
    parent = os.path.dirname(abs_path)
    tmp_path = None
    try:
        with tempfile.NamedTemporaryFile(
            mode="w",
            dir=parent,
            prefix=prefix,
            delete=False,
            encoding="utf-8",
            errors="surrogateescape",
        ) as tf:
            tmp_path = tf.name
            tf.write(content)
            tf.flush()
        os.replace(tmp_path, path)
    except OSError as exc:
        if tmp_path is not None:
            try:
                os.unlink(tmp_path)
            except OSError:
                pass
        raise LinkLastError(f"failed to write {path}: {exc}") from exc


def find_output_target(tokens: list[str]) -> str:
    i = 0
    n = len(tokens)
    while i < n:
        tok = tokens[i]
        if tok == "-o" and i + 1 < n:
            base = os.path.basename(tokens[i + 1])
            if base:
                return base
            i += 2
            continue
        if tok.startswith("-o") and len(tok) > 2:
            base = os.path.basename(tok[2:])
            if base:
                return base
        i += 1
    return "link"


def main(argv: list[str]) -> None:
    if "--" not in argv:
        raise LinkLastError("missing -- separator")
    sep = argv.index("--")
    last = argv[:sep]
    cmd = argv[sep + 1 :]
    if not last:
        raise LinkLastError("missing archive names before --")
    if len(set(last)) != len(last):
        raise LinkLastError("duplicate archive name in target list")
    if not cmd:
        raise LinkLastError("missing link command after --")

    last_set = set(last)
    linker = cmd[0]
    cli_args = cmd[1:]

    # Parse top-level CLI args and any @rsp files without modifying disk.
    # Track every response file realpath referenced anywhere across top-level
    # CLI args and nested @file inclusions in one shared set so any overlap
    # (duplicate top-level, nested+top-level, or shared nested @common.rsp)
    # fails closed before modifying any file or recording any order.
    # Each entry is either ("tok", str) or ("rsp", orig_arg, rsp_path, list[str]).
    entries: list[tuple] = []
    rsp_indices: list[int] = []
    seen_all_rsp_realpaths: set[str] = set()

    for arg in cli_args:
        if is_response_file_ref(arg):
            rsp_path = arg[1:]
            toks = read_rsp_recursive(rsp_path, (), seen_all_rsp_realpaths)
            rsp_indices.append(len(entries))
            entries.append(("rsp", arg, rsp_path, toks))
        else:
            entries.append(("tok", arg))

    # Locate and remove requested last archives across CLI and all response files.
    found: dict[str, list[str]] = {name: [] for name in last}
    other_archives: list[str] = []
    filtered_entries: list[tuple] = []

    for entry in entries:
        if entry[0] == "tok":
            tok = entry[1]
            base = os.path.basename(tok)
            if base in last_set:
                found[base].append(tok)
            else:
                if tok.endswith(".a"):
                    other_archives.append(tok)
                filtered_entries.append(entry)
        else:
            _, orig_arg, rsp_path, toks = entry
            new_toks: list[str] = []
            modified = False
            for tok in toks:
                base = os.path.basename(tok)
                if base in last_set:
                    found[base].append(tok)
                    modified = True
                else:
                    if tok.endswith(".a"):
                        other_archives.append(tok)
                    new_toks.append(tok)
            filtered_entries.append(("rsp", orig_arg, rsp_path, new_toks, modified))

    # Validate exact single occurrence BEFORE modifying any file.
    ordered: list[str] = []
    for name in last:
        hits = found[name]
        if len(hits) != 1:
            raise LinkLastError(
                f"{name} occurs {len(hits)} times on the link line (expected 1)"
            )
        ordered.append(hits[0])

    tail_append = ordered + other_archives

    # Determine final CLI argv, modified response files, and resolved token order.
    rsp_writes: list[tuple[str, list[str]]] = []
    final_cli: list[str] = [linker]
    resolved_tokens: list[str] = []

    if not rsp_indices:
        for entry in filtered_entries:
            tok = entry[1]
            final_cli.append(tok)
            resolved_tokens.append(tok)
        final_cli.extend(tail_append)
        resolved_tokens.extend(tail_append)
    else:
        last_rsp_pos = max(
            idx for idx, e in enumerate(filtered_entries) if e[0] == "rsp"
        )
        # Absorb trailing CLI tokens after the last @rsp (except -o <out> / -o<out>)
        # into the last @rsp before ordered + other_archives so moved archives are
        # strictly after every other archive and CLI never grows.
        absorbed: list[str] = []
        kept_trailing_cli: list[str] = []
        i = last_rsp_pos + 1
        n = len(filtered_entries)
        while i < n:
            tok = filtered_entries[i][1]
            if tok == "-o":
                kept_trailing_cli.append(tok)
                if i + 1 < n:
                    kept_trailing_cli.append(filtered_entries[i + 1][1])
                    i += 2
                else:
                    i += 1
            elif tok.startswith("-o") and len(tok) > 2:
                kept_trailing_cli.append(tok)
                i += 1
            else:
                absorbed.append(tok)
                i += 1

        for idx in range(last_rsp_pos + 1):
            entry = filtered_entries[idx]
            if entry[0] == "tok":
                tok = entry[1]
                final_cli.append(tok)
                resolved_tokens.append(tok)
            else:
                _, orig_arg, rsp_path, new_toks, modified = entry
                if idx == last_rsp_pos:
                    new_toks = new_toks + absorbed + tail_append
                    modified = True
                if modified:
                    rsp_writes.append((rsp_path, new_toks))
                final_cli.append(orig_arg)
                resolved_tokens.extend(new_toks)

        final_cli.extend(kept_trailing_cli)
        resolved_tokens.extend(kept_trailing_cli)

    # Record resolved archive order BEFORE mutating .rsp files so any recording
    # failure fails closed with zero side effects on .rsp files.
    record_order = os.environ.get("MOTIS_LINK_LAST_RECORD_ORDER", "")
    record_dir = os.environ.get("MOTIS_LINK_LAST_RECORD_DIR", "")
    if record_order or record_dir:
        resolved_archives = [t for t in resolved_tokens if t.endswith(".a")]
        if record_order:
            record_path = record_order
        else:
            target = find_output_target(resolved_tokens)
            record_path = os.path.join(record_dir, f"{target}.archive-order.txt")
        order_text = (
            "\n".join(resolved_archives) + "\n" if resolved_archives else ""
        )
        atomic_write_text(record_path, order_text, ".link_last_order.")

    # Rewrite modified .rsp files atomically in place.
    for rsp_path, toks in rsp_writes:
        rsp_text = (
            "\n".join(quote_libiberty_token(t) for t in toks) + "\n"
            if toks
            else ""
        )
        atomic_write_text(rsp_path, rsp_text, ".link_last_rsp.")

    try:
        os.execvp(final_cli[0], final_cli)
    except OSError as exc:
        raise LinkLastError(f"failed to execute {final_cli[0]}: {exc}") from exc


try:
    main(sys.argv[1:])
except LinkLastError as err:
    print(f"link_last.sh: {err}", file=sys.stderr)
    sys.exit(1)
' "$@"
