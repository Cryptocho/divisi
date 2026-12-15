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


EXAMPLES = """Examples (keep one persistent session; candidates stay private, audition is offline):
  export DIVISI_SOCKET=/absolute/runtimeDirectory/gateway.sock
  PYTHONPATH=python .venv/bin/python -m divisi --accept-audio shell
  divisi> branch create take-b --from-revision r42
  divisi> edit --branch take-b --base-revision r42 --label '滤波器微调' --ops '[{"op":"parameter.set","target":"lead-filter/cutoff","value":12000,"unit":"Hz"}]'
  divisi> commit --branch take-b --transaction-id <transaction-id-from-edit> --expected-head <current-head>
  divisi> listen --branch take-b
  divisi> analyze --branch take-b --params '{"start_frame":0,"end_frame":48000,"signal":{"kind":"probe","probe_id":"synth-id/voice/0/out"},"outputs":["metrics"]}'
  divisi> resync --branch take-b --known-revision r42 --previous-session-id <last-session> --previous-project-epoch <project-epoch> --previous-monitor-epoch <monitor-epoch> --after-sequence 71


Optional find/analyze/compare/render/execute/tap/focus/media operations are accepted only
when the connected Gateway advertises the method and the active grant/media scope permits it.
MCP `tools/list` contains only methods advertised by the live Gateway.

Keep the shell open through branch/edit/commit: an anonymous identity is random per connection.
Replace the transaction/head placeholders with values from the JSON replies. Reconnection needs
the persisted project/monitor epochs with the cursor and the host-issued `--client-identity`
plus `--grant-file` (owner-only mode 0600), or `DIVISI_GRANT`;
credentials are never persisted by the SDK or CLI. UTF-8 JSON is printed; media is omitted unless
the modality and local-reference or inline transport were explicitly negotiated.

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

def _text_arg(value: str, *, label: str) -> str:
    if value == "-":
        return sys.stdin.read()
    if value.startswith("@"):
        return Path(value[1:]).read_text(encoding="utf-8")
    return value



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
    create.add_argument("--idempotency-key")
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

    inspect = sub.add_parser("inspect", help="inspect the project snapshot or stable History selection")
    inspect.add_argument("--branch")
    inspect.add_argument("--revision")
    inspect.add_argument("--base-revision")
    inspect.add_argument("--transaction-id")
    inspect.add_argument("--object")
    inspect.add_argument("--id")
    inspect.add_argument("--fields", help="comma-separated field paths")
    inspect.add_argument("--selectors", metavar="JSON|@FILE|-",
                         help="explicit History selector array for object=selection")
    inspect.add_argument("--offset", type=int, default=0)
    inspect.add_argument("--limit", type=int, default=100)

    find = sub.add_parser("find", help="search authorized stable IDs/names (only when Gateway advertises find)")
    find.add_argument("query", nargs="?", default=None)
    find.add_argument("--branch", required=True)
    find.add_argument("--revision")
    find.add_argument("--base-revision")
    find.add_argument("--transaction-id")
    find.add_argument("--entity")
    find.add_argument("--offset", type=int, default=0)
    find.add_argument("--limit", type=int, default=100)

    rewind = sub.add_parser("rewind", help="create a new candidate branch from an older revision")
    rewind.add_argument("revision")
    rewind.add_argument("--name")
    rewind.add_argument("--idempotency-key")

    for command, help_text in (("listen", "request a bounded offline audition (host-advertised)"),
                               ("observe", "request an authorized off-screen view (host-advertised)"),
                               ("analyze", "analyze an authorized snapshot (P2c method; host-advertised)")):
        cmd = sub.add_parser(command, help=help_text)
        cmd.add_argument("--branch", required=True)
        cmd.add_argument("--revision")
        _add_json_params(cmd)

    render = sub.add_parser("render", help="request a grant-authorized export (only when Gateway advertises render)")
    render.add_argument("--branch")
    render.add_argument("--revision")
    _add_json_params(render)

    compare = sub.add_parser("compare", help="compare authorized snapshots/previews (only when Gateway advertises compare)")
    _add_json_params(compare)

    execute = sub.add_parser("execute", help="request sandbox proposals only (requires an advertised method and grant)")
    execute.add_argument("--branch", required=True)
    execute.add_argument("--base-revision", required=True)
    execute.add_argument("--source", required=True, metavar="TEXT|@FILE|-",
                         help="Python source text, a UTF-8 @FILE, or - for stdin")
    execute.add_argument("--context", metavar="JSON|@FILE",
                         help="optional JSON object supplied as sandbox context")
    execute.add_argument("--idempotency-key")

    monitor = sub.add_parser("monitor", help="poll authorized gateway events (requires host shared-monitor grant)")
    monitor.add_argument("--after-sequence", type=int)
    monitor.add_argument("--limit", type=int, default=100)

    focus = sub.add_parser("focus", help="share an explicit focus range; does not move transport (host/grant-gated)")
    focus.add_argument("--branch", required=True)
    focus.add_argument("--revision", required=True)
    focus.add_argument("--start-frame", type=int, required=True)
    focus.add_argument("--end-frame", type=int, required=True)
    focus.add_argument("--track-id")

    tap = sub.add_parser("tap", help="bounded shared-monitor realtime capture (only when Live tap methods are advertised)")
    tap_sub = tap.add_subparsers(dest="tap_action", required=True)
    tap_start = tap_sub.add_parser("start", help="start an owner-scoped capture (requires --accept-audio and host availability)")
    tap_start.add_argument("--branch", required=True)
    tap_start.add_argument("--revision", required=True)
    tap_start.add_argument("--source-id", required=True)
    tap_start.add_argument("--duration-ms", required=True, type=int)
    tap_start.add_argument("--idempotency-key")
    tap_poll = tap_sub.add_parser("poll", help="read one bounded sample page")
    tap_poll.add_argument("tap_id")
    tap_poll.add_argument("--offset", type=int, default=0)
    tap_poll.add_argument("--limit", type=int, default=1024)
    tap_cancel = tap_sub.add_parser("cancel", help="cancel an owned realtime tap")
    tap_cancel.add_argument("tap_id")

    media = sub.add_parser("media", help="retrieve inline artifact chunks only when negotiated and advertised")
    media_sub = media.add_subparsers(dest="media_action", required=True)
    chunk = media_sub.add_parser("chunk", help="fetch one Base64 chunk (explicit --inline-audio or --inline-images opt-in)")
    chunk.add_argument("job_id")
    chunk.add_argument("artifact_id")
    chunk.add_argument("--offset", type=int, default=0)
    chunk.add_argument("--max-bytes", type=int, default=512 * 1024)

    diff = sub.add_parser("diff", help="compare two authorized immutable revisions")
    diff.add_argument("--branch", required=True)
    diff.add_argument("--base-revision", required=True)
    diff.add_argument("--candidate-revision", required=True)
    diff.add_argument("--offset", type=int, default=0)
    diff.add_argument("--limit", type=int, default=100)

    resync = sub.add_parser("resync", help="read an authorized branch summary/diff and resume events across monitor epochs")
    resync.add_argument("--branch", required=True)
    resync.add_argument("--known-revision", required=True)
    resync.add_argument("--after-sequence", type=int, help="cursor paired with prior project and monitor epochs")
    resync.add_argument("--previous-client-id", help="identity.client_id from the prior connection")
    resync.add_argument("--previous-session-id", help="identity.session_id from the prior connection")
    resync.add_argument("--previous-project-epoch", type=int, help="project_epoch paired with --after-sequence")
    resync.add_argument("--previous-monitor-epoch", help="monitor_epoch paired with --after-sequence")
    resync.add_argument("--pending-transactions", metavar="JSON|@FILE|-", default="[]",
                        help="JSON array of {branch,base_revision,transaction_id} staged transactions")
    resync.add_argument("--diff-page-size", type=int, default=1000)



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
    parser.add_argument("--accept-audio", action="store_true",
                        help="declare ability to receive authorized audio")
    parser.add_argument("--accept-images", action="store_true",
                        help="declare ability to receive authorized images")
    parser.add_argument("--accept-local-file-refs", action="store_true",
                        help="explicitly allow authorized MIME-matched local media references")
    parser.add_argument("--inline-audio", action="store_true",
                        help="explicitly negotiate inline audio chunks; references require --accept-local-file-refs")
    parser.add_argument("--inline-images", action="store_true",
                        help="explicitly negotiate inline image chunks; references require --accept-local-file-refs")
    _add_commands(parser)
    return parser


def _run(client: DivisiClient, args: argparse.Namespace) -> Any:
    command = args.command
    if command == "branch":
        if args.branch_action == "create":
            return client.branch(args.name, from_revision=args.from_revision,
                                 source_branch=args.source_branch, private=True,
                                 idempotency_key=args.idempotency_key)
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
        selectors = _json_arg(args.selectors, label="selectors") if args.selectors else None
        if selectors is not None and (not isinstance(selectors, list) or
                                      any(not isinstance(item, dict) for item in selectors)):
            raise ValueError("--selectors must decode to a JSON array of History selector objects")
        return client.inspect(
            branch=args.branch, revision=args.revision, base_revision=args.base_revision,
            transaction_id=args.transaction_id, object=args.object, id=args.id,
            fields=fields, selectors=selectors, offset=args.offset, limit=args.limit,
        )
    if command == "find":
        return client.find(args.query, branch=args.branch, revision=args.revision,
                           base_revision=args.base_revision, transaction_id=args.transaction_id,
                           entity=args.entity, offset=args.offset, limit=args.limit)
    if command == "rewind":
        return client.rewind(args.revision, name=args.name, idempotency_key=args.idempotency_key)
    if command in {"listen", "observe", "analyze"}:
        options = _json_arg(args.params, label="params")
        if not isinstance(options, dict):
            raise ValueError("--params must decode to a JSON object")
        if not args.branch:
            raise ValueError(f"{command} requires --branch; observation never switches the active mix")
        option_branch = options.pop("branch", args.branch)
        if option_branch != args.branch:
            raise ValueError("--params branch conflicts with --branch")
        option_revision = options.pop("revision", args.revision)
        if args.revision is not None and option_revision != args.revision:
            raise ValueError("--params revision conflicts with --revision")
        revision = args.revision if args.revision is not None else option_revision
        return getattr(client, command)(branch=args.branch, revision=revision, **options)
    if command == "render":
        options = _json_arg(args.params, label="params")
        if not isinstance(options, dict):
            raise ValueError("--params must decode to a JSON object")
        if args.branch is not None:
            options.setdefault("branch", args.branch)
        if args.revision is not None:
            options.setdefault("revision", args.revision)
        if not options.get("branch"):
            raise ValueError("render requires --branch or branch in --params")
        return client.render(**options)
    if command == "compare":
        options = _json_arg(args.params, label="params")
        if not isinstance(options, dict):
            raise ValueError("--params must decode to a JSON object")
        return client.compare(**options)
    if command == "execute":
        source = _text_arg(args.source, label="source")
        context = _json_arg(args.context, label="context") if args.context is not None else None
        return client.execute(branch=args.branch, base_revision=args.base_revision,
                              source=source, context=context,
                              idempotency_key=args.idempotency_key)
    if command == "monitor":
        return client.monitor(after_sequence=args.after_sequence, limit=args.limit)
    if command == "diff":
        return client.diff(args.branch, args.base_revision, args.candidate_revision,
                           offset=args.offset, limit=args.limit)
    if command == "resync":
        pending = _json_arg(args.pending_transactions, label="pending-transactions")
        if not isinstance(pending, list) or any(not isinstance(item, dict) for item in pending):
            raise ValueError("--pending-transactions must decode to an array of transaction objects")
        return client.resync(
            args.branch, args.known_revision, after_sequence=args.after_sequence,
            pending_transactions=pending, previous_client_id=args.previous_client_id,
            previous_session_id=args.previous_session_id,
            previous_project_epoch=args.previous_project_epoch,
            previous_monitor_epoch=args.previous_monitor_epoch,
            diff_page_size=args.diff_page_size,
        )
    if command in {"undo", "redo"}:
        return getattr(client, command)(args.branch)
    if command == "focus":
        return client.focus(branch=args.branch, revision=args.revision,
                            start_frame=args.start_frame, end_frame=args.end_frame,
                            track_id=args.track_id)
    if command == "tap":
        if args.tap_action == "start":
            return client.tap_start(branch=args.branch, revision=args.revision,
                                    source_id=args.source_id, duration_ms=args.duration_ms,
                                    idempotency_key=args.idempotency_key)
        if args.tap_action == "poll":
            return client.tap_poll(args.tap_id, offset=args.offset, limit=args.limit)
        if args.tap_action == "cancel":
            return client.tap_cancel(args.tap_id)
    if command == "media":
        if args.media_action == "chunk":
            return client.media_chunk(args.job_id, args.artifact_id, offset=args.offset,
                                      max_bytes=args.max_bytes).as_json()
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


def _client_capabilities(args: argparse.Namespace) -> dict[str, bool] | None:
    caps: dict[str, bool] = {}
    if args.accept_local_file_refs:
        caps["local_file_refs"] = True
    elif args.inline_audio or args.inline_images:
        caps["local_file_refs"] = False
    if args.accept_audio or args.inline_audio:
        caps["audio"] = True
    if args.accept_images or args.inline_images:
        caps["image"] = True
    if args.inline_audio or args.inline_images:
        caps["inline_media"] = True
    return caps or None


def main(argv: Sequence[str] | None = None) -> int:
    _utf8_stdio()
    parser = build_parser()
    args = parser.parse_args(argv)
    if args.command == "shell":
        action_parser = build_action_parser()
    try:
        grant = read_grant_file(args.grant_file) if args.grant_file else None
        with DivisiClient(args.socket, client_identity=args.client_identity, grant=grant,
                          capabilities=_client_capabilities(args)) as client:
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
