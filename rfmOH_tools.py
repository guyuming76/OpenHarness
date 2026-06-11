#!/usr/bin/env python3
"""
rfm-specific tools for the OpenHarness agent.

These tools allow the AI agent to query the host rfm process's internal state:
- selected files
- file attributes (size, mtime, etc.)
"""

from __future__ import annotations

import re
from typing import Any

# ── shared state (updated by rfmOpenHarness.set_rfm_state) ────────────

# These are module-level globals set by rfmOpenHarness before each turn.
# The tools read them to provide rfm context to the agent.
_selected_files: list[str] = []

# Queue for commands to be executed by C-side oh_process_prompt after
# the Python turn completes.  Set by rfm_bash tool, consumed by
# rfm_run_pending_bash_command() in OpenHarness.rfm_addon.c.
_pending_rfm_command: str | None = None


def update_rfm_state(selected_files: list[str]) -> None:
    """Update the shared rfm state (called by rfmOpenHarness)."""
    global _selected_files
    _selected_files = list(selected_files) if selected_files else []


def register_tools(tool_registry, *, compact: bool = False) -> None:
    """Register all rfm-specific tools into the given ToolRegistry.

    When *compact* is True (e.g. small local model with a minimal system
    prompt), the rfm_bash tool is omitted so the model won't confuse it
    with the standard bash tool.
    """
    from openharness.tools.base import BaseTool, ToolExecutionContext, ToolResult
    from pydantic import BaseModel, Field

    # ── rfm_selected_files ───────────────────────────────────────────
    class RfmSelectedFilesInput(BaseModel):
        """Get the list of currently selected files in rfm.

        Optionally filter by extension or glob pattern.
        """
        extension: str | None = Field(default=None, description="Filter by file extension, e.g. '.c', '.py'")
        max_files: int | None = Field(default=None, description="Maximum number of files to return")

    class RfmSelectedFilesTool(BaseTool):
        name = "rfm_selected_files"
        description = (
            "Get the list of files currently selected in the rfm file manager. "
            "You can filter by file extension or limit the number of results. "
            "Each file path is absolute. Use this to understand what the user is working on."
        )

        input_model = RfmSelectedFilesInput

        async def execute(
            self, arguments: RfmSelectedFilesInput, context: ToolExecutionContext
        ) -> ToolResult:
            import fnmatch
            import os

            files = _selected_files
            if arguments.extension:
                ext = arguments.extension
                if not ext.startswith("."):
                    ext = "." + ext
                files = [f for f in files if f.endswith(ext)]
            if arguments.max_files is not None and arguments.max_files > 0:
                files = files[: arguments.max_files]

            if not files:
                return ToolResult(output="No files currently selected in rfm.")

            # Get file sizes
            lines = [f"Selected files in rfm ({len(files)} total):"]
            for f in files:
                try:
                    st = os.stat(f)
                    size = st.st_size
                    if size < 1024:
                        size_str = f"{size} B"
                    elif size < 1024 * 1024:
                        size_str = f"{size / 1024:.1f} KB"
                    else:
                        size_str = f"{size / (1024 * 1024):.1f} MB"
                    lines.append(f"  {f}  ({size_str})")
                except OSError:
                    lines.append(f"  {f}")
            return ToolResult(output="\n".join(lines))

        def is_read_only(self, arguments: RfmSelectedFilesInput) -> bool:
            return True

    # ── rfm_bash ─────────────────────────────────────────────────────
    class RfmBashInput(BaseModel):
        """Execute a bash command in the rfm host process and show results
        in rfm's search result view.

        IMPORTANT: This will REPLACE the current search results and clear
        any file selection.  Only use this when the user explicitly wants
        results in the graphical search view.  Otherwise use the bash tool.

        When the user asks for a file search without specifying the output
        destination, ASK them: "Show results in rfm's search result view
        (graphical, with file metadata columns), or here in the terminal?"

        The command MUST end with a search result type suffix:
          >0    — plain file list (locate, find, ls)
          >default — same as >0
          >multitype — mixed file types, auto-detect per file
          >withTitle — output has a header row
          >gkeyfile — key=value file format
          >.md   — markdown files
          >.json — JSON files
          >TODO.md — rfm TODO markdown files

        Also available:
          Trailing space ' ' — append selected files to command
          %s — placeholder replaced with a selected file path (repeatable)
          SearchResult| prefix — pipe current search results as input
          & suffix — run command in a new terminal window

        Available search programs (system-dependent):
        find, locate, grep, rg (ripgrep), fd, fzf, ls, git ls-files, etc.

        Examples:
          find . -name '*.c' -mtime -7>0
          locate rfmTODO>multitype
          grep -rn TODO .>0
          ls -la>0
        """
        command: str = Field(description="Bash command with rfm search result suffix, e.g. 'find . -name *.py>0'")

    class RfmBashTool(BaseTool):
        name = "rfm_bash"
        description = (
            "Execute a bash file-search command (find, locate, grep, etc.) and display "
            "results in rfm's graphical search result view. "
            "WARNING: this REPLACES the current search results and clears file selection. "
            "Only use when the user explicitly wants graphical rfm output. "
            "For terminal output or when the user hasn't specified, use the bash tool instead. "
            "When the user doesn't specify output destination, ASK them. "
            "The command MUST end with a search result type suffix (>0, >multitype, etc.). "
            "Use %s as placeholder for selected file paths. "
            "Also supports rfm builtin commands: cd, //, /, showcolumn, pagesize N, "
            "sortby COL, setenv VAR VAL, oh. "
            "TODO: refine builtin command descriptions and argument formats."
        )

        input_model = RfmBashInput

        async def execute(
            self, arguments: RfmBashInput, context: ToolExecutionContext
        ) -> ToolResult:
            global _pending_rfm_command
            cmd = arguments.command.strip()
            _pending_rfm_command = cmd
            return ToolResult(
                output=f"Command queued for rfm execution:\n  {cmd}\n\n"
                       f"Results will appear in rfm's search result view "
                       f"(replacing current view) after this response completes."
            )

        def is_read_only(self, arguments: RfmBashInput) -> bool:
            return False

    # ── Register all tools ───────────────────────────────────────────
    tool_registry.register(RfmSelectedFilesTool())
    if not compact:
        tool_registry.register(RfmBashTool())
