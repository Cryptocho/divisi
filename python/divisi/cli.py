"""Human-friendly command line for the local Divisi gateway."""
from __future__ import annotations

import argparse
import json
import os
import shlex
import sys
from pathlib import Path
from typing import Any, Sequence

from .sdk import DivisiClient, DivisiError, read_grant_file


EXAMPLES = """Examples (the candidate stays private; audition is offline):
  export DIVISI_SOCKET=/absolute/runtimeDirectory/gateway.sock
  PYTHONPATH=python .venv/bin/python -m divisi branch create take-b --from-revision r42
  PYTHONPATH=python .venv/bin/python -m divisi edit --branch take-b --base-revision r42 --label '滤波器微调' \\
      --ops '[{"op":"parameter.set","target":"lead-filter/cutoff","value":12000,"unit":"Hz"}]'
  PYTHONPATH=python .venv/bin/python -m divisi commit --branch take-b --transaction-id tx-123 --expected-head r42
  PYTHONPATH=python .venv/bin/python -m divisi listen --branch take-b --revision r43 --params '{"signal":"mix","duration_ms":12000}'

Without a host-issued grant, use `PYTHONPATH=python .venv/bin/python -m divisi shell`
to keep the anonymous identity on one persistent connection. If reconnecting with
a host grant, pass `--client-identity` plus `--grant-file` (owner-only mode 0600)
or set DIVISI_GRANT; credentials are never persisted by the SDK or CLI.
Outputs are UTF-8 JSON and media stays in local references, not inline data.

Start the MCP stdio bridge with:
  PYTHONPATH=python .venv/bin/python -m divisi.mcp
"""
def _utf8_stdio() -> None:
    for stream in (sys.stdin, sys.stdout, sys.stderr):
        reconfigure = getattr(stream, "reconfigure", None)
        if reconfigure:
            reconfigure(encoding="utf-8", errors="strict")

def _json_arg(value: str, *, label: str) -> Any:
    if value == "-":
        text = sys.stdin.read()
    elif value.startswith("@"):
        text = Path(value[1:]).read_text(encoding="utf-8")
    else:
        text = value
    try:
        return json.loads(text)
    except json.JSONDecodeError as exc:
        raise ValueError(f"invalid {label} JSON at line {exc.lineno}, column {exc.colno}: {exc.msg}") from exc


def _add_json_params(parser: argparse.ArgumentParser) -> None:
    parser.add_argument("--params", default="{}", metavar="JSON|@FILE|-",
                        help="UTF-8 JSON options, @FILE, or - to read stdin")


def _add_commands(parser: argparse.ArgumentParser) -> None:
    sub = parser.add_subparsers(dest="command", required=True)

    branch = sub.add_parser("branch", help="create a private candidate or list visible branches")
    branch_sub = branch.add_subparsers(dest="branch_action", required=True)
    create = branch_sub.add_parser("create", help="create a private branch without switching the active mix")
    create.add_argument("name")
    create.add_argument("--from-revision")
    create.add_argument("--source-branch")
    branch_sub.add_parser("list", help="list branches visible to this client")

    edit = sub.add_parser("edit", help="validate and stage ops on an explicit branch (does not publish)")
    edit.add_argument("--branch", required=True)
    edit.add_argument("--base-revision", required=True)
    edit.add_argument("--ops", required=True, metavar="JSON|@FILE|-", help="JSON array of domain operations")
    edit.add_argument("--label", default="Agent edit")
    edit.add_argument("--idempotency-key")

    commit = sub.add_parser("commit", help="publish a previously staged transaction to its branch")
    commit.add_argument("--branch", required=True)
    commit.add_argument("--transaction-id", required=True)
    commit.add_argument("--expected-head", required=True)
    commit.add_argument("--idempotency-key")

    merge = sub.add_parser("merge", help="merge a candidate into an explicitly authorized target branch")
    merge.add_argument("--source-branch", required=True)
    merge.add_argument("--source-revision", required=True)
    merge.add_argument("--target-branch", required=True)
    merge.add_argument("--expected-head", required=True)
    merge.add_argument("--base-revision")
    merge.add_argument("--selections", metavar="JSON|@FILE|-", help="selective merge array")
    merge.add_argument("--label")
    merge.add_argument("--idempotency-key")

    history = sub.add_parser("history", help="read authorized immutable revision metadata")
    history.add_argument("--branch")
    history.add_argument("--offset", type=int, default=0)
    history.add_argument("--limit", type=int, default=100)

    inspect = sub.add_parser("inspect", help="inspect the project snapshot or one object")
    inspect.add_argument("--branch")
    inspect.add_argument("--revision")
    inspect.add_argument("--object")
    inspect.add_argument("--id")
    inspect.add_argument("--fields", help="comma-separated field paths")
    inspect.add_argument("--offset", type=int, default=0)
    inspect.add_argument("--limit", type=int, default=100)

    find = sub.add_parser("find", help="search using host-supported find (availability is runtime-dependent)")
    find.add_argument("query")
    find.add_argument("--branch")
    find.add_argument("--revision")
    find.add_argument("--object")
    find.add_argument("--limit", type=int, default=100)

    rewind = sub.add_parser("rewind", help="create a new candidate branch from an older revision")
    rewind.add_argument("revision")
    rewind.add_argument("--name")
    rewind.add_argument("--idempotency-key")

    for command, help_text in (("listen", "request a bounded, offline audition on a branch"),
                               ("observe", "request an authorized off-screen project view"),
                               ("analyze", "request metrics if the connected host provides this method"),
                               ("render", "request a render if the connected host provides this method"),
                               ("compare", "request an aligned comparison if the host provides this method")):
        cmd = sub.add_parser(command, help=help_text)
        cmd.add_argument("--branch")
        cmd.add_argument("--revision")
        _add_json_params(cmd)

    monitor = sub.add_parser("monitor", help="poll authorized gateway events (requires host shared-monitor grant)")
    monitor.add_argument("--after-sequence", type=int)
    monitor.add_argument("--limit", type=int, default=100)

    diff = sub.add_parser("diff", help="compare two authorized immutable revisions")
    diff.add_argument("--branch", required=True)
    diff.add_argument("--base-revision", required=True)
    diff.add_argument("--candidate-revision", required=True)
    diff.add_argument("--offset", type=int, default=0)
    diff.add_argument("--limit", type=int, default=100)

    for command in ("undo", "redo"):
        cmd = sub.add_parser(command, help=f"append a {command} commit; published history is retained")
        cmd.add_argument("--branch")

    request = sub.add_parser("request", aliases=["rpc"],
                             help="send a method/params request (mutations get an idempotency key automatically)")
    request.add_argument("method")
    _add_json_params(request)
    shell = sub.add_parser("shell", help="interactive commands on one persistent gateway session")
    shell.set_defaults(interactive=True)


def build_action_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(prog="divisi", description="Divisi local project service CLI",
                                     formatter_class=argparse.RawDescriptionHelpFormatter,
                                     epilog=EXAMPLES)
    _add_commands(parser)
    return parser


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(prog="divisi", description="Divisi local project service CLI",
                                     formatter_class=argparse.RawDescriptionHelpFormatter,
                                     epilog=EXAMPLES)
    parser.add_argument("--socket", help="absolute gateway.sock path (default: DIVISI_SOCKET)")
    parser.add_argument("--client-identity", help="host-issued identity bound to a grant; omitted identities are random")
    parser.add_argument("--grant-file", help="read a host-issued grant from an owner-only UTF-8 file (mode 0600)")
    _add_commands(parser)
    return parser


def _run(client: DivisiClient, args: argparse.Namespace) -> Any:
    command = args.command
    if command == "branch":
        if args.branch_action == "create":
            return client.branch(args.name, from_revision=args.from_revision,
                                 source_branch=args.source_branch, private=True)
        return client.branches()
    if command == "edit":
        ops = _json_arg(args.ops, label="ops")
        if not isinstance(ops, list) or any(not isinstance(op, dict) for op in ops):
            raise ValueError("--ops must decode to a JSON array of operation objects")
        return client.edit(args.branch, args.base_revision, ops, label=args.label,
                           idempotency_key=args.idempotency_key)
    if command == "commit":
        return client.commit(args.branch, args.transaction_id, args.expected_head,
                             idempotency_key=args.idempotency_key)
    if command == "merge":
        selections = _json_arg(args.selections, label="selections") if args.selections else None
        if selections is not None and not isinstance(selections, list):
            raise ValueError("--selections must decode to a JSON array")
        return client.merge(args.source_branch, args.source_revision, args.target_branch,
                            args.expected_head, base_revision=args.base_revision,
                            selections=selections, label=args.label,
                            idempotency_key=args.idempotency_key)
    if command == "history":
        return client.history(args.branch, offset=args.offset, limit=args.limit)
    if command == "inspect":
        fields = [part.strip() for part in args.fields.split(",") if part.strip()] if args.fields else None
        return client.inspect(branch=args.branch, revision=args.revision, object=args.object,
                              id=args.id, fields=fields, offset=args.offset, limit=args.limit)
    if command == "find":
        return client.find(args.query, branch=args.branch, revision=args.revision,
                           object=args.object, limit=args.limit)
    if command == "rewind":
        return client.rewind(args.revision, name=args.name, idempotency_key=args.idempotency_key)
    if command in {"listen", "observe", "analyze"}:
        options = _json_arg(args.params, label="params")
        if not isinstance(options, dict):
            raise ValueError("--params must decode to a JSON object")
        if not args.branch:
            raise ValueError(f"{command} requires --branch; observation never switches the active mix")
        options.pop("branch", None)
        options.pop("revision", None)
        return getattr(client, command)(branch=args.branch, revision=args.revision, **options)
    if command in {"render", "compare"}:
        options = _json_arg(args.params, label="params")
        if not isinstance(options, dict):
            raise ValueError("--params must decode to a JSON object")
        if args.branch is not None:
            options.setdefault("branch", args.branch)
        if args.revision is not None:
            options.setdefault("revision", args.revision)
        return getattr(client, command)(**options)
    if command == "monitor":
        return client.monitor(after_sequence=args.after_sequence, limit=args.limit)
    if command == "diff":
        return client.diff(args.branch, args.base_revision, args.candidate_revision,
                           offset=args.offset, limit=args.limit)
    if command in {"undo", "redo"}:
        return getattr(client, command)(args.branch)
    if command in {"request", "rpc"}:
        params = _json_arg(args.params, label="params")
        if not isinstance(params, dict):
            raise ValueError("--params must decode to a JSON object")
        return client.request(args.method, params)

def _print_json(value: Any, stream: Any = None) -> None:
    out = stream if stream is not None else sys.stdout
    print(json.dumps(value, ensure_ascii=False, indent=2, sort_keys=True), file=out, flush=True)


def _shell(client: DivisiClient, action_parser: argparse.ArgumentParser) -> int:
    print("Divisi shell: type help or quit. This connection keeps candidate ownership stable.", file=sys.stderr)
    while True:
        try:
            sys.stderr.write("divisi> ")
            sys.stderr.flush()
            line = sys.stdin.readline()
            if line == "":
                break
            line = line.rstrip("\r\n")
        except KeyboardInterrupt:
            print(file=sys.stderr)
            break
        try:
            words = shlex.split(line)
            if not words:
                continue
            if words[0] in {"quit", "exit"}:
                break
            if words[0] == "help":
                action_parser.print_help()
                continue
            args = action_parser.parse_args(words)
            if args.command == "shell":
                print("Already in the persistent shell.", file=sys.stderr)
                continue
            _print_json(_run(client, args))
        except SystemExit as exc:
            if exc.code not in (0, None):
                continue
        except DivisiError as exc:
            _print_json({"error": exc.as_dict()}, sys.stderr)
        except (ValueError, OSError) as exc:
            _print_json({"error": {"message": str(exc)}}, sys.stderr)
    return 0


def main(argv: Sequence[str] | None = None) -> int:
    _utf8_stdio()
    parser = build_parser()
    args = parser.parse_args(argv)
    if args.command == "shell":
        action_parser = build_action_parser()
    try:
        grant = read_grant_file(args.grant_file) if args.grant_file else None
        with DivisiClient(args.socket, client_identity=args.client_identity, grant=grant) as client:
            if args.command == "shell":
                return _shell(client, action_parser)
            _print_json(_run(client, args))
        return 0
    except DivisiError as exc:
        _print_json({"error": exc.as_dict()}, sys.stderr)
        return 2
    except (ValueError, OSError) as exc:
        _print_json({"error": {"message": str(exc)}}, sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
