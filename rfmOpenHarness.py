#!/usr/bin/env python3
"""
rfm OpenHarness Agent — runs OpenHarness in-process inside rfm via embedded Python.

Architecture:
    rfm (C/GTK)  --[oh builtin cmd]-->  OpenHarness.rfm_addon.c
                                              │
                                              │  PyGILState_Ensure()
                                              │  rfmOpenHarness.run(args_list)
                                              ▼
                                         rfmOpenHarness (sync facade)
                                              │
                                              │  _parse_oh_args()  ← mirrors full OH CLI
                                              │  init() / ask()
                                              ▼
                                         OpenHarness Runtime
                                         (build_runtime / handle_line)

This file is loaded by the OpenHarness.rfm_addon.c global addon.
It lives alongside the addon .c file (addon_dir).
"""

from __future__ import annotations

import asyncio
import logging
import os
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
            self._console.print(f"  [bold cyan]\u2699 {event.tool_name}[/bold cyan] ...")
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

    # ── high-level entry point (called from C) ─────────────────────

    def run(self, args: list[str]) -> None:
        """Parse OH CLI args and execute.  Called from cmdOpenHarness in C.

        Reuses OH's own typer/Click argument parser — no duplicated arg
        definitions.  New OH CLI flags are automatically recognised.
        """
        params = _parse_oh_args(args)
        if params is None:
            return  # --help / --version already printed by Click

        # Priority: --cwd flag (set from selected file context) > rfm PWD
        cur_path = params.get("cwd") or os.environ.get("PWD") or os.environ.get("HOME") or "/"

        # Handle --resume (session continuation from file context menu)
        restore_messages = None
        restore_tool_metadata = None
        resume = params.get("resume")
        continue_session = params.get("continue_session")
        if continue_session or resume is not None:
            from openharness.services.session_storage import (
                load_session_by_id,
                load_session_snapshot,
            )
            if continue_session:
                session_data = load_session_snapshot(cur_path)
            elif resume == "" or resume is None:
                # --resume with no value: show picker (not applicable for rfm context menu)
                session_data = None
            else:
                session_data = load_session_by_id(cur_path, resume)
            if session_data:
                cur_path = session_data.get("cwd") or cur_path
                restore_messages = session_data.get("messages")
                restore_tool_metadata = session_data.get("tool_metadata")
                if not params.get("model"):
                    params["model"] = session_data.get("model")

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

        self.set_rfm_state(cur_path, [])

        if params.get("print_mode") is not None:
            self.ask(params["print_mode"].strip(), continuous=False)
        else:
            self.ask("", continuous=True)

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

    def ask(self, prompt: str, continuous: bool = False) -> str:
        if self._loop is None or self._bundle is None:
            return "Error: OpenHarness not initialised. Call init() first."
        if continuous:
            return self._loop.run_until_complete(self._async_repl(prompt))
        else:
            return self._loop.run_until_complete(self._async_ask(prompt))

    def shutdown(self) -> None:
        if self._loop is None or self._bundle is None:
            return
        try:
            self._loop.run_until_complete(self._async_shutdown())
        except Exception:
            import traceback
            traceback.print_exc(file=sys.stderr)
        finally:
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

        _register_rfm_tools(self._bundle.tool_registry)

        console.print(
            f"[green]OpenHarness ready[/green] "
            f"[dim](model={self._bundle.engine.model})[/dim]"
        )

    async def _async_ask(self, prompt: str) -> str:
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
            await handle_line(
                self._bundle, prompt,
                print_system=_print_system,
                render_event=self._renderer,
                clear_output=_clear,
            )
        except MaxTurnsExceeded:
            console.print("[yellow]\u23f1  Max turns exceeded.[/yellow]")

        return self._renderer.collected_text

    async def _async_repl(self, initial_prompt: str = "") -> str:
        from openharness.ui.runtime import handle_line
        from openharness.engine.query import MaxTurnsExceeded
        from rich.console import Console
        console = Console(force_terminal=True)

        console.print()
        console.print("[bold]OpenHarness continuous mode[/bold]")
        console.print(
            "[dim]Type /quit or /exit to return to rfm; "
            "/help for available commands[/dim]"
        )
        console.print()

        prompt = initial_prompt.strip()
        collected = ""

        async def _print_system(msg: str) -> None:
            console.print(f"[yellow]{msg}[/yellow]")

        async def _clear() -> None:
            pass

        while True:
            if prompt:
                self._renderer.reset()
                try:
                    await handle_line(
                        self._bundle, prompt,
                        print_system=_print_system,
                        render_event=self._renderer,
                        clear_output=_clear,
                    )
                except MaxTurnsExceeded:
                    console.print("[yellow]\u23f1  Max turns exceeded.[/yellow]")
                collected += self._renderer.collected_text

            try:
                next_input = input("oh> ").strip()
            except (EOFError, KeyboardInterrupt):
                console.print("[dim]Returning to rfm[/dim]")
                break

            if next_input in ("/quit", "/exit", "/q"):
                console.print("[dim]Returning to rfm[/dim]")
                break

            prompt = next_input if next_input else ""

        return collected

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


def _register_rfm_tools(tool_registry) -> None:
    try:
        from rfmOH_tools import register_tools
        register_tools(tool_registry)
    except ImportError:
        pass
