#!/usr/bin/env python3
"""
rfm OpenHarness Agent — runs OpenHarness in-process inside rfm via embedded Python.

Architecture:
    rfm readline thread  ──reedline_readline("oh>")──►  user input
         │
         │  "oh> fix the bug"  (reedline handles multi-line paste)
         ▼
    parse_and_exec_command_in_gtk_thread  (GTK thread)
         │
         │  check_cmd_interpretor → OH cmdInterpretor
         │  cmdTransformer==NULL → direct callback (no subprocess)
         ▼
    oh_process_prompt(customCallBackFunc)
         │  PyGILState_Ensure()
         │  process_prompt(prompt, cwd, session_id)
         ▼
    rfmOpenHarness.process_prompt()            ← one turn
         │  init() / handle_line() / save_snapshot
         │  permission prompts y/N via input() (brief GTK block, OK)
         ▼
    PyGILState_Release()

This file is loaded by the OpenHarness.rfm_addon.c global addon.
It lives alongside the addon .c file (addon_dir).
"""

from __future__ import annotations

import asyncio
import logging
import os
import signal
import sys
from typing import Any

# ── fix terminal experience inside rfm's embedded Python ──────────
if hasattr(sys.stdout, "reconfigure"):
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
if hasattr(sys.stderr, "reconfigure"):
    sys.stderr.reconfigure(encoding="utf-8", errors="replace")

try:
    import readline  # noqa: F401
except ImportError:
    pass

# ── ensure OpenHarness is importable ──────────────────────────────────
_ADDON_DIR = os.path.dirname(os.path.abspath(__file__))

_OH_SRC = os.environ.get("OPENHARNESS_SRC", os.path.join(_ADDON_DIR, "src"))
if _OH_SRC not in sys.path:
    sys.path.insert(0, _OH_SRC)

_OH_VENV = os.environ.get("OPENHARNESS_VENV", os.path.join(_ADDON_DIR, ".venv"))
if _OH_VENV and os.path.isdir(_OH_VENV):
    _venv_site = os.path.join(
        _OH_VENV, "lib",
        f"python{sys.version_info.major}.{sys.version_info.minor}",
        "site-packages",
    )
    if os.path.isdir(_venv_site) and _venv_site not in sys.path:
        sys.path.insert(0, _venv_site)
    _venv_bin = os.path.join(_OH_VENV, "bin")
    if os.path.isdir(_venv_bin):
        os.environ["PATH"] = _venv_bin + os.pathsep + os.environ.get("PATH", "")

# ── auto-start Bing→DDG search proxy (China-friendly) ───────────────
# NOTE: must be after _OH_VENV setup because the proxy needs httpx from the venv.
# Uses venv's python3, NOT sys.executable — in embedded Python (rfm)
# sys.executable is the host app, which would spawn another rfm GUI window.
_PROXY_HOST = os.environ.get("OPENHARNESS_SEARCH_PROXY_HOST", "127.0.0.1")
_PROXY_PORT = int(os.environ.get("OPENHARNESS_SEARCH_PROXY_PORT", "18080"))
_PROXY_URL = f"http://{_PROXY_HOST}:{_PROXY_PORT}/search"

def _find_python() -> str:
    """Return a usable Python interpreter path.
    
    In embedded Python (e.g. rfm), sys.executable is the host application,
    NOT a Python interpreter.  We use the venv's python3 instead.
    """
    venv_python = os.path.join(_OH_VENV, "bin", "python3")
    if os.path.isfile(venv_python):
        return venv_python
    # Fallback for non-embedded use: sys.executable is valid Python
    if "python" in os.path.basename(sys.executable).lower():
        return sys.executable
    return "python3"

def _ensure_search_proxy() -> None:
    """Start the local Bing→DDG search proxy if not already running."""
    import subprocess as _sp
    import socket as _sk

    # Check if proxy is already listening
    try:
        with _sk.create_connection((_PROXY_HOST, _PROXY_PORT), timeout=0.5):
            pass  # proxy is up
    except (OSError, ConnectionRefusedError):
        proxy_script = os.path.join(_ADDON_DIR, "web_search_bing_proxy.py")
        if not os.path.isfile(proxy_script):
            return
        _sp.Popen(
            [_find_python(), proxy_script,
             "--host", _PROXY_HOST, "--port", str(_PROXY_PORT)],
            stdout=_sp.DEVNULL, stderr=_sp.DEVNULL,
            start_new_session=True,
        )

_ensure_search_proxy()
if not os.environ.get("OPENHARNESS_WEB_SEARCH_URL"):
    os.environ["OPENHARNESS_WEB_SEARCH_URL"] = _PROXY_URL


# ── debug helper ────────────────────────────────────────────────────
_DEBUG_LOG = "/tmp/rfm_oh_debug.txt"

def _debug_log(msg: str) -> None:
    import datetime
    try:
        with open(_DEBUG_LOG, "a") as f:
            f.write(f"[{datetime.datetime.now().isoformat()}] {msg}\n")
    except Exception:
        pass


# ═══════════════════════════════════════════════════════════════════════
#  Arg parser — reuses OH's own Click parser (no duplication)
# ═══════════════════════════════════════════════════════════════════════

def _parse_oh_args(args: list[str]) -> dict | None:
    """Parse OH CLI args using OH's own typer/Click argument definitions.

    Returns a dict of parsed params, or None when --help/--version was
    requested (output already printed to stdout by Click).
    """
    import click
    from openharness.cli import app
    from typer.main import get_command

    click_cmd = get_command(app)
    try:
        ctx = click_cmd.make_context("oh", list(args))
    except click.exceptions.Exit:
        return None  # --help / --version already handled
    return ctx.params


# ═══════════════════════════════════════════════════════════════════════
#  Permission prompt (terminal-based)
# ═══════════════════════════════════════════════════════════════════════

async def _rfm_permission_prompt(tool_name: str, reason: str) -> bool:
    from rich.console import Console
    console = Console(force_terminal=True, stderr=True)
    console.print(
        f"\n[bold yellow]Allow tool?[/bold yellow]  "
        f"tool=[cyan]{tool_name}[/cyan]  reason=[dim]{reason}[/dim]"
    )
    try:
        answer = input("  [y/N] → ").strip().lower()
    except EOFError:
        return False
    return answer in ("y", "yes")


async def _rfm_ask_user(question: str) -> str:
    from rich.console import Console
    console = Console(force_terminal=True, stderr=True)
    console.print(f"\n[bold yellow]?[/bold yellow] {question}")
    try:
        return input("  > ").strip()
    except EOFError:
        return ""


# ═══════════════════════════════════════════════════════════════════════
#  Stream renderer
# ═══════════════════════════════════════════════════════════════════════

class _StreamRenderer:
    """Collects streaming output, prints to stdout with color."""

    def __init__(self) -> None:
        self.collected_text = ""
        from rich.console import Console
        self._console = Console(force_terminal=True, color_system="auto")

    def reset(self) -> None:
        self.collected_text = ""

    async def __call__(self, event: Any) -> None:
        from openharness.engine.stream_events import (
            AssistantTextDelta, AssistantTurnComplete, ErrorEvent,
            StatusEvent, ToolExecutionStarted, ToolExecutionCompleted,
        )
        if isinstance(event, AssistantTextDelta):
            self.collected_text += event.text
            self._console.print(event.text, end="", markup=False, highlight=False)
        elif isinstance(event, AssistantTurnComplete):
            self._console.print()
        elif isinstance(event, ErrorEvent):
            self._console.print(f"\n[red bold]\u2717 {event.message}[/red bold]")
        elif isinstance(event, StatusEvent) and event.message:
            self._console.print(f"  [dim]\u2026 {event.message}[/dim]")
        elif isinstance(event, ToolExecutionStarted):
            from openharness.ui.output import _summarize_tool_input
            summary = _summarize_tool_input(event.tool_name, event.tool_input)
            self._console.print(f"  [bold cyan]\u2699 {event.tool_name}[/bold cyan] [dim]{summary}[/dim]")
        elif isinstance(event, ToolExecutionCompleted):
            if event.is_error:
                self._console.print(f"  [red]\u2717 {event.tool_name} failed[/red]")


# ═══════════════════════════════════════════════════════════════════════
#  RFMOpenHarness — singleton manager
# ═══════════════════════════════════════════════════════════════════════

class RFMOpenHarness:
    """Singleton manager for an in-process OpenHarness session."""

    def __init__(self) -> None:
        self._bundle = None
        self._loop: asyncio.AbstractEventLoop | None = None
        self._renderer = _StreamRenderer()
        self._model: str | None = None
        self._api_key: str | None = None
        self._base_url: str | None = None
        self._api_format: str | None = None
        self._system_prompt_override: str | None = None
        self._permission_mode: str | None = None
        self._effort: str | None = None
        self._max_turns: int = 0
        self._debug: bool = False
        self._base_system_prompt: str = ""
        self._rfm_cur_path: str = "/"
        self._rfm_selected_files: list[str] = []

    # ── main entry point (called from C via oh_process_prompt) ─────

    def process_prompt(
        self,
        prompt: str,
        cwd: str | None = None,
        session_id: str | None = None,
        selected_files_str: str | None = None,
    ) -> bool:
        """Process one turn of dialogue.  Called from C's oh_process_prompt.

        Returns True to continue OH, False to quit back to rfm bash prompt.

        rfm context (cwd, selected files) is passed as explicit arguments
        from C code rather than via environment variables, because Python's
        os.environ / os.getenv can return stale cached values in embedded mode.
        """
        from rich.console import Console
        console = Console(force_terminal=True)

        prompt = (prompt or "").strip()

        # Parse selected files from C side (newline-separated full paths)
        self._pending_selected_files = (
            [f for f in selected_files_str.split("\n") if f]
            if selected_files_str else []
        )
        _debug_log(
            f"process_prompt: prompt={prompt!r} selected_files={self._pending_selected_files!r}"
        )

        # Empty prompt: just init / continue (CLI mode)
        if not prompt:
            cli_args = []
            if cwd:
                cli_args.extend(["--cwd", cwd])
            if session_id:
                cli_args.extend(["--resume", session_id])
            _debug_log(f"empty prompt, cwd={cwd!r} session_id={session_id!r} cli_args={cli_args!r}")
            restore_messages = self._ensure_init_from_cli(cli_args)
            if restore_messages and self._loop is not None:
                self._loop.run_until_complete(self._async_replay_messages(restore_messages))
            return True

        # CLI flags: init from args, no LLM message
        if prompt.startswith("-"):
            import shlex
            try:
                cli_args = shlex.split(prompt)
            except ValueError:
                cli_args = prompt.split()
            if cwd:
                cli_args.extend(["--cwd", cwd])
            if session_id:
                cli_args.extend(["--resume", session_id])
            self._ensure_init_from_cli(cli_args)
            return True

        # Everything else: delegate to handle_line (OH commands + messages)
        if self._bundle is None:
            cli_args = []
            if cwd:
                cli_args.extend(["--cwd", cwd])
            if session_id:
                cli_args.extend(["--resume", session_id])
            self._ensure_init_from_cli(cli_args)

        # Sync rfm state before each turn (selected files may have changed)
        if self._bundle is not None:
            cur = cwd or os.getcwd()
            self.set_rfm_state(
                cur,
                getattr(self, "_pending_selected_files", []) or [],
            )

        # Install Python's SIGINT handler so asyncio can cancel on Ctrl+C.
        # (rfm blocks SIGINT globally; the C addon unblocks it before
        # calling us.  Python's default_int_handler writes to asyncio's
        # wakeup fd, which is required for the event loop to actually
        # wake up and raise KeyboardInterrupt.)
        signal.signal(signal.SIGINT, signal.default_int_handler)

        try:
            should_continue = self._loop.run_until_complete(self._async_ask(prompt))
        except KeyboardInterrupt:
            console.print("\n[dim]Interrupted (Ctrl+C)[/dim]")
            should_continue = True  # stay in OH mode
        if not should_continue:
            # /exit command: clean shutdown
            _debug_log(f"calling shutdown()")
            self.shutdown()
            _debug_log(f"shutdown() done, _bundle={self._bundle!r} _loop={self._loop!r}")
        return should_continue

    def _ensure_init_from_cli(self, args: list[str]) -> list | None:
        """Initialise OH runtime from CLI-style args, if not already up.
        
        Returns the restored messages list if --resume was used, else None."""
        if self._bundle is not None:
            _debug_log(f"bundle already set, returning early")
            return None  # already initialised

        params = _parse_oh_args(args)
        if params is None:
            _debug_log(f"_parse_oh_args returned None")
            return None

        # Click --cwd has a default (str(Path.cwd())) evaluated at import
        # time, so params.get("cwd") is always truthy even when --cwd was
        # not explicitly passed.  Only honor it when it appears in args.
        cwd_from_args = None
        if "--cwd" in args:
            try:
                idx = args.index("--cwd")
                if idx + 1 < len(args):
                    cwd_from_args = args[idx + 1]
            except ValueError:
                pass
        pwd_env = os.environ.get("PWD")
        real_cwd = os.getcwd()
        click_default = params.get("cwd")
        _debug_log(f"args={args!r} cwd_from_args={cwd_from_args!r} PWD={pwd_env!r} getcwd()={real_cwd!r} click_default_cwd={click_default!r}")
        # PWD env var may be stale (not updated by rfm's cd builtin),
        # but rfm does chdir() in set_rfm_curPath_internal, so os.getcwd()
        # always reflects the real current directory.
        cur_path = (cwd_from_args or real_cwd
                    or os.environ.get("HOME") or "/")
        _debug_log(f"resolved cur_path={cur_path!r}")

        from openharness.services.session_storage import resolve_session_params

        resolved = resolve_session_params(
            cwd=cur_path,
            continue_session=params.get("continue_session", False),
            resume=params.get("resume"),
            model=params.get("model"),
        )
        restore_messages = None
        restore_tool_metadata = None
        if resolved is not None:
            cur_path = resolved["cwd"]
            restore_messages = resolved["restore_messages"]
            restore_tool_metadata = resolved["restore_tool_metadata"]
            if not params.get("model"):
                params["model"] = resolved["model"]
            if not params.get("system_prompt"):
                params["system_prompt"] = resolved.get("system_prompt")

        self.init(
            cur_path=cur_path,
            model=params.get("model"),
            api_key=params.get("api_key"),
            base_url=params.get("base_url"),
            api_format=params.get("api_format"),
            system_prompt=params.get("system_prompt"),
            permission_mode=params.get("permission_mode"),
            effort=params.get("effort"),
            max_turns=params.get("max_turns") or 0,
            debug=params.get("debug", False),
            restore_messages=restore_messages,
            restore_tool_metadata=restore_tool_metadata,
        )

        self.set_rfm_state(cur_path,
            getattr(self, "_pending_selected_files", []) or [])

        return restore_messages

    # ── public API ─────────────────────────────────────────────────

    def init(
        self,
        cur_path: str,
        model: str | None = None,
        api_key: str | None = None,
        base_url: str | None = None,
        api_format: str | None = None,
        system_prompt: str | None = None,
        permission_mode: str | None = None,
        effort: str | None = None,
        max_turns: int = 0,
        debug: bool = False,
        restore_messages: list[dict] | None = None,
        restore_tool_metadata: dict[str, object] | None = None,
    ) -> bool:
        """Initialise OpenHarness runtime.  Returns True on success."""
        if self._loop is not None:
            return True  # already initialised

        self._model = model
        self._api_key = api_key
        self._base_url = base_url
        self._api_format = api_format
        self._system_prompt_override = system_prompt
        self._permission_mode = permission_mode
        self._effort = effort
        self._max_turns = max_turns
        self._debug = debug

        self._loop = asyncio.new_event_loop()
        asyncio.set_event_loop(self._loop)
        try:
            self._loop.run_until_complete(self._async_init(
                cur_path,
                restore_messages=restore_messages,
                restore_tool_metadata=restore_tool_metadata,
            ))
        except Exception:
            import traceback
            traceback.print_exc(file=sys.stderr)
            self._loop.close()
            self._loop = None
            return False
        return True

    def set_rfm_state(self, cur_path: str,
                      selected_files: list[str] | None = None) -> None:
        if self._bundle is None:
            return
        self._rfm_cur_path = cur_path
        self._rfm_selected_files = selected_files or []
        self._bundle.engine.cwd = cur_path
        try:
            from rfmOH_tools import update_rfm_state
            update_rfm_state(cur_path, self._rfm_selected_files)
        except ImportError:
            pass

    async def _async_replay_messages(self, messages: list[dict]) -> None:
        """Replay restored conversation messages to the terminal."""
        from rich.console import Console
        from openharness.engine.stream_events import AssistantTextDelta, AssistantTurnComplete
        from openharness.api.usage import UsageSnapshot
        from openharness.engine.messages import ConversationMessage

        console = Console(force_terminal=True)
        console.print("[yellow]Session restored:[/yellow]")
        for msg_dict in messages:
            msg = ConversationMessage.model_validate(msg_dict)
            if msg.role == "user":
                console.print(f"[yellow]> {msg.text}[/yellow]")
            elif msg.role == "assistant" and msg.text.strip():
                await self._renderer(AssistantTextDelta(text=msg.text))
                await self._renderer(AssistantTurnComplete(message=msg, usage=UsageSnapshot()))

    def shutdown(self) -> None:
        if self._loop is None or self._bundle is None:
            return
        try:
            self._loop.run_until_complete(self._async_shutdown())
        except Exception:
            import traceback
            traceback.print_exc(file=sys.stderr)
        finally:
            # Cancel all pending tasks (e.g. SSE decoder streams) before
            # closing the loop to avoid "Task was destroyed but it is pending!"
            # and "coroutine method 'aclose' was never awaited" warnings.
            pending = asyncio.all_tasks(self._loop)
            if pending:
                for task in pending:
                    task.cancel()
                self._loop.run_until_complete(
                    asyncio.gather(*pending, return_exceptions=True)
                )
            # Finalize any remaining async generators (e.g. httpx
            # BoundAsyncStream) so their aclose() is properly awaited.
            self._loop.run_until_complete(self._loop.shutdown_asyncgens())
            self._loop.close()
            self._loop = None
            self._bundle = None

    # ── async internals ──────────────────────────────────────────────

    async def _async_init(self, cur_path: str,
                          restore_messages: list[dict] | None = None,
                          restore_tool_metadata: dict[str, object] | None = None) -> None:
        from openharness.ui.runtime import build_runtime, start_runtime
        from rich.console import Console
        console = Console(force_terminal=True)

        if self._debug:
            logging.basicConfig(
                level=logging.DEBUG,
                format="%(asctime)s [%(name)s] %(levelname)s %(message)s",
                stream=sys.stderr,
            )
            logging.getLogger("openharness").setLevel(logging.DEBUG)
        elif os.environ.get("OPENHARNESS_LOG_LEVEL"):
            lvl = getattr(logging,
                          os.environ["OPENHARNESS_LOG_LEVEL"].upper(),
                          logging.WARNING)
            logging.basicConfig(
                level=lvl,
                format="%(asctime)s [%(name)s] %(levelname)s %(message)s",
                stream=sys.stderr,
            )

        if self._effort:
            os.environ["OPENHARNESS_EFFORT"] = self._effort

        self._bundle = await build_runtime(
            cwd=cur_path,
            model=self._model,
            max_turns=self._max_turns if self._max_turns > 0 else None,
            api_key=self._api_key,
            base_url=self._base_url,
            api_format=self._api_format,
            permission_prompt=_rfm_permission_prompt,
            ask_user_prompt=_rfm_ask_user,
            permission_mode=self._permission_mode or "default",
            restore_messages=restore_messages,
            restore_tool_metadata=restore_tool_metadata,
        )
        await start_runtime(self._bundle)

        if self._system_prompt_override:
            self._base_system_prompt = (
                self._system_prompt_override + "\n\n" +
                _build_rfm_system_prompt_extension(cur_path)
            )
        else:
            rfm_context = _build_rfm_system_prompt_extension(cur_path)
            self._base_system_prompt = (
                self._bundle.engine.system_prompt + "\n\n" + rfm_context
            )
        self._bundle.engine.set_system_prompt(self._base_system_prompt)

        _register_rfm_tools(self._bundle.tool_registry,
                           compact=self._system_prompt_override is not None)

        console.print(
            f"[green]OpenHarness ready[/green] "
            f"[dim](model={self._bundle.engine.model})[/dim]"
        )

    async def _async_ask(self, prompt: str) -> bool:
        """Process a single prompt through the OH engine (one turn).

        Returns True to continue, False to exit (e.g. /exit command)."""
        from openharness.ui.runtime import handle_line
        from openharness.engine.query import MaxTurnsExceeded
        from rich.console import Console
        console = Console(force_terminal=True)

        self._renderer.reset()

        if self._bundle is not None:
            rfm_state = _build_rfm_state_section(
                getattr(self, "_rfm_cur_path", self._bundle.cwd),
                getattr(self, "_rfm_selected_files", []),
            )
            self._bundle.engine.set_system_prompt(
                self._base_system_prompt + rfm_state
            )

        async def _print_system(msg: str) -> None:
            console.print(f"[yellow]{msg}[/yellow]")

        async def _clear() -> None:
            pass

        try:
            return await handle_line(
                self._bundle, prompt,
                print_system=_print_system,
                render_event=self._renderer,
                clear_output=_clear,
            )
        except MaxTurnsExceeded:
            console.print("[yellow]\u23f1  Max turns exceeded.[/yellow]")
            return True

    async def _async_shutdown(self) -> None:
        from openharness.ui.runtime import close_runtime
        from rich.console import Console
        console = Console(force_terminal=True)
        if self._bundle is not None:
            await close_runtime(self._bundle)
        console.print("[dim]OpenHarness shut down.[/dim]")


# ═══════════════════════════════════════════════════════════════════════
#  Singleton
# ═══════════════════════════════════════════════════════════════════════

_instance: RFMOpenHarness | None = None


def get_instance() -> RFMOpenHarness:
    global _instance
    if _instance is None:
        _instance = RFMOpenHarness()
    return _instance


# ═══════════════════════════════════════════════════════════════════════
#  rfm system-prompt context
# ═══════════════════════════════════════════════════════════════════════

def _build_rfm_system_prompt_extension(cur_path: str) -> str:
    return f"""# Host Environment
You are running as an embedded AI agent inside **rfm**, a GTK-based file manager.
The current working directory is: {cur_path}

You have full access to the filesystem through your standard tools (read_file,
write_file, edit_file, bash, etc.).  You can help the user with file management,
code analysis, git operations, and any other task.

The user may have files selected in rfm's file list (see host_file_selections in
the dynamic state below).  Use read_file to inspect selected files.

## rfm File Search Commands

rfm has a graphical **search result view** (single instance) that can display
file listings with rich metadata columns.  Use the **rfm_bash** tool to route
output there.

**CRITICAL — when to use rfm_bash vs bash:**
- Use **rfm_bash** only when the user explicitly asks to see results in rfm's
  graphical search view (e.g. "show in rfm", "display in the file manager",
  "list in the search results view").
- Otherwise, use the regular **bash** tool — output goes to the terminal.
- When the user asks a file search without specifying the output destination,
  ASK them: "Show results in rfm's search result view (graphical, with file
  metadata columns), or here in the terminal?"
- Remind the user that displaying in rfm's search result view will REPLACE
  the current search results and clear any file selection.

### Search result type suffixes (append to your command after '>'):
- **>0** or **>default** — plain file list: locate, find, ls, grep -l
- **>multitype** — mixed file types, auto-detects processor per file
- **>withTitle** — output has a header row (column names on first line)
- **>gkeyfile** — key=value file format (gtk keyfile)
- **>.md** — markdown files with key-value extraction
- **>.json** — JSON key-value files
- **>TODO.md** — rfm TODO markdown files

### Other rfm command syntax:
- Trailing space: appends currently selected files to the command
- **SearchResult|** prefix: pipes current search result view as input
- **&** suffix: opens command in a new terminal window
- **%s** placeholder: replaced with a selected file path (repeatable)

### Available search programs (system-dependent):
find, locate, grep, rg (ripgrep), fd, fzf, ls, git ls-files, etc.

### Examples:
- `find . -name '*.py' -mtime -7>0` — recently modified Python files
- `locate rfmTODO>multitype` — find TODO items with rich metadata
- `grep -rn FIXME .>0` — show FIXME lines with line numbers
- `ls -la>0` — show hidden files in current directory

## rfm Builtin Commands (run at rfm prompt, not via tools)
- **cd** — change directory (cd SPACE: enter selected file's directory)
- **//** — toggle directory/search result view
- **/** — toggle icon/list view
- **showcolumn** — show/hide/reorder list columns
- **pagesize N** — set items per page in search result view
- **sortby COL** — sort by column
- **setenv VAR VAL** — set environment variable
- **oh** — switch to OpenHarness AI mode
"""


def _build_rfm_state_section(cur_path: str,
                              selected_files: list[str]) -> str:
    lines = ["\n# Current Host State", f"- Host cwd: {cur_path}"]
    if selected_files:
        lines.append(f"- Host selected files ({len(selected_files)}):")
        for f in selected_files:
            lines.append(f"  - {f}")
    else:
        lines.append("- Host selected files: (none)")
    return "\n".join(lines)


def _register_rfm_tools(tool_registry, *, compact: bool = False) -> None:
    try:
        from rfmOH_tools import register_tools
        register_tools(tool_registry, compact=compact)
    except ImportError:
        pass
