#include <gtk/gtk.h>
#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <signal.h>
#define PY_SSIZE_T_CLEAN
#include <Python.h>
#include <rfm_addon.h>

extern void add_toolbar_buttons(GtkWidget ***buttons, const RFM_ToolButton button_definitions[], const size_t size);
extern void remove_toolbar_buttons(GtkWidget ***buttons, const size_t size);
extern const stdin_cmd_interpretor stdin_cmd_interpretors[];
extern int ProcessJsonInCmdOutputFromSearchResult(CALLER_OWN gchar *oneline, gboolean new_search, const char** cmdtemplate, const RFM_FileAttributes* fileAttributes, RFM_ChildAttribs* child_attribs);
extern char rfm_historyFile_ParentDirectory[PATH_MAX];
extern void load_history_for_prompt();
extern void save_current_history();
//extern void ResumeReadInput();

#ifdef rfmChinese
   #define OH_NAME "OpenHarness 智能体"
   #define OH_BUTTON_TOOLTIP "启动 OpenHarness AI 连续对话"
   #define OH_SESSION_LIST "OpenHarness 会话列表"
   #define OH_SESSION_LIST_PROJECT "OpenHarness 当前项目会话"
   #define OH_SESSION_SIMILARITY "OpenHarness 会话相似度(GUI阻塞状态使用，即]命令提示状态)"
   #define OH_SESSION_DETAIL "OpenHarness 会话详情"
   #define OH_SESSION_RESUME_newTerm "OpenHarness 会话延续(新终端窗口)"
   #define OH_CWD_WARNING "OpenHarness: rfm 内不支持 --cwd 参数。请先在 rfm 中用 cd 命令切换到目标目录，再运行 oh 命令。"
   #define OH_SLEEP "\033[33mctrl+c 停止\033[0m"
#else
   #define OH_NAME "OpenHarness AI"
   #define OH_BUTTON_TOOLTIP "Start OpenHarness continuous conversation"
   #define OH_SESSION_LIST "OpenHarness session list"
   #define OH_SESSION_LIST_PROJECT "OpenHarness project sessions"
   #define OH_SESSION_SIMILARITY "OpenHarness session similarity(use in ] command status)"
   #define OH_SESSION_DETAIL "OpenHarness session detail"
   #define OH_SESSION_RESUME_newTerm "OpenHarness session resume in new term"
   #define OH_SLEEP "\033[33mctrl+c to stop\033[0m"
   #define OH_CWD_WARNING "OpenHarness: --cwd is not supported inside rfm. Please use rfm's cd command to switch to the desired working directory first, then run 'oh' again."
#endif

RFM_ADDON_RESOURCE_TYPE addon_resource = {0};
const enum RFM_ADDON_TYPE addon_type = Global;

/* ── Python embedding state ─────────────────────────────────────────── */
static PyObject *py_oh_module = NULL;
static PyObject *py_oh_instance = NULL;

/* ── Ensure Python OH module & instance are ready ──────────────────── */
static gboolean oh_ensure_python(void) {
    if (!Py_IsInitialized()) {
        g_warning("OpenHarness: Python not initialized. Run 'py' command first.");
        return FALSE;
    }
    PyGILState_STATE gstate = PyGILState_Ensure();

    if (py_oh_module == NULL) {
        PyRun_SimpleString("import sys, os");
        gchar *insert_path = g_strdup_printf("sys.path.insert(0, '%s')",
                                              addon_resource.addon_dir);
        PyRun_SimpleString(insert_path);
        g_free(insert_path);

        py_oh_module = PyImport_ImportModule("rfmOpenHarness");
        if (py_oh_module == NULL) {
            PyErr_Print(); PyErr_Clear();
            PyGILState_Release(gstate);
            g_warning("OpenHarness: failed to import rfmOpenHarness from %s",
                      addon_resource.addon_dir);
            return FALSE;
        }
    }

    if (py_oh_instance == NULL) {
        PyObject *get_inst = PyObject_GetAttrString(py_oh_module, "get_instance");
        if (get_inst == NULL) {
            PyErr_Print(); PyErr_Clear();
            PyGILState_Release(gstate);
            return FALSE;
        }
        py_oh_instance = PyObject_CallObject(get_inst, NULL);
        Py_DECREF(get_inst);
        if (py_oh_instance == NULL) {
            PyErr_Print(); PyErr_Clear();
            PyGILState_Release(gstate);
            return FALSE;
        }
    }

    PyGILState_Release(gstate);
    return TRUE;
}

extern stdin_cmd_interpretor *current_stdin_cmd_interpretor_pointer;
extern gchar *Addon_Prompt;

/* ── customCallBackFunc: process one OH prompt (persistent dialogue) ── */

/* volatile flag so oh_process_prompt can detect Ctrl+C during sleep(3)
 * and abort before calling Python.  sig_atomic_t guarantees safe
 * read/write from a signal handler. */
static volatile sig_atomic_t oh_got_sigint = 0;

/* SIGINT handler that sets Python's interrupt flag.  This causes
 * KeyboardInterrupt to be raised in Python code at the next interpreter
 * check, allowing asyncio to cancel the current operation gracefully
 * instead of killing the entire rfm process. */
static void oh_sigint_handler(int sig) {
    (void)sig;
    oh_got_sigint = 1;
    if (Py_IsInitialized())
        PyErr_SetInterrupt();
}

/* ── rfm_exec_bash_for_search_result ──────────────────────────────────
 *
 * Called from Python (via pending-command mechanism) to run a bash
 * command with >0 / >multitype suffix through rfm's pipeline so
 * results appear in the GTK search result view.
 *
 * Must be called on the GTK main thread (which is guaranteed during
 * oh_process_prompt).
 */
extern gboolean parse_and_exec_command_in_gtk_thread(
    gchar *readlineResult, gboolean from_stdin_readline,
    const stdin_cmd_interpretor *cmd_interpretor_pointer,
    RFM_ChildAttribs *childAttribs);

static void rfm_run_pending_bash_command(void) {
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *py_mod = PyImport_ImportModule("rfmOH_tools");
    if (py_mod == NULL) {
        PyErr_Clear();
        PyGILState_Release(gstate);
        return;
    }
    PyObject *py_cmd = PyObject_GetAttrString(py_mod, "_pending_rfm_command");
    if (py_cmd == NULL || py_cmd == Py_None) {
        Py_XDECREF(py_cmd);
        Py_DECREF(py_mod);
        PyGILState_Release(gstate);
        return;
    }
    const char *cmd_str = PyUnicode_AsUTF8(py_cmd);
    if (cmd_str == NULL) {
        PyErr_Clear();
        PyObject_SetAttrString(py_mod, "_pending_rfm_command", Py_None);
        Py_DECREF(py_cmd);
        Py_DECREF(py_mod);
        PyGILState_Release(gstate);
        return;
    }
    if (cmd_str[0] != '\0') {
        gchar *cmd_dup = g_strdup(cmd_str);
        /* Must be heap-allocated: g_spawn_wrapper_ runs async and the
         * callback (ExecCallback_freeChildAttribs → free_child_attribs)
         * does g_free(child_attribs) at rfm.c:958.  Stack allocation
         * would leave a dangling pointer after this function returns. */
        RFM_ChildAttribs *attrs = g_new0(RFM_ChildAttribs, 1);
        /* nested call: don't kill OH's readline thread */
        attrs->parse_and_exec_stdin_command_in_gtk_thread_called_nested_so_do_not_new_readlineThread_afterwards = TRUE;
        parse_and_exec_command_in_gtk_thread(cmd_dup, FALSE,
                                             &stdin_cmd_interpretors[0], attrs);
    }
    /* clear pending command */
    PyObject_SetAttrString(py_mod, "_pending_rfm_command", Py_None);
    Py_DECREF(py_cmd);
    Py_DECREF(py_mod);
    PyGILState_Release(gstate);
}

static void oh_process_prompt(RFM_ChildAttribs *childAttribs) {
    if (!oh_ensure_python()) return;

    /* rfm sets SIGINT to SIG_IGN so Ctrl+C in readline won't kill rfm.
     * However, during OH operations (Python LLM calls), we need Ctrl+C
     * to be deliverable so the user can cancel long-running operations.
     * Install a handler that sets Python's interrupt flag — this causes
     * KeyboardInterrupt in the running async task without killing rfm. */
    struct sigaction sa_old;
    struct sigaction sa_intr = { .sa_handler = oh_sigint_handler, .sa_flags = 0 };
    sigemptyset(&sa_intr.sa_mask);
    sigaction(SIGINT, &sa_intr, &sa_old);

    /* Read prompt from childAttribs->readlineResultString, NOT from
     * getenv("OH_PROMPT").  The env var is only set on prefix match
     * ("oh> /help"); when already switched to OH cmdInterpretor and
     * the user types "/help" directly, the env var is stale/empty.
     * readlineResultString always has the actual user input. */
    const char *prompt = "";
    if (childAttribs && childAttribs->readlineResultString)
        prompt = childAttribs->readlineResultString->str;

    /* cwd: rfm_curPath is always up-to-date because set_rfm_curPath_internal()
     * calls both chdir() and g_setenv("rfm_curPath",…).  C's getenv() is
     * NOT affected by the embedded-Python-env-caching issue.
     *
     * IMPORTANT: getenv() returns a pointer to the environment block which
     * may be relocated by any setenv/putenv call (including from Python's
     * os.environ).  We g_strdup here so the pointer stays valid across the
     * sleep(3) and PyGILState_Ensure below. */
    gchar *cwd_copy = getenv("rfm_curPath") ? g_strdup(getenv("rfm_curPath")) : NULL;
    const char *cwd = cwd_copy;
    /* session-id: --resume is now parsed by Python's CLI, always NULL here */
    const char *session_id = NULL;

    /* Extract selected files.  Same getenv caveat as cwd above. */
    gchar *selected_files_copy = NULL;
    const char *selected_files_str = NULL;
    if (childAttribs) {
        const char *rfm_sel = getenv("RFM_SELECTED_FILES");
        if (rfm_sel && rfm_sel[0] != '\0') {
            selected_files_copy = g_strdup(rfm_sel);
            selected_files_str = selected_files_copy;
        }
    }

    if (g_strcmp0(childAttribs->readlineResultString->str,"")!=0 && childAttribs->readlineResultString->str[0]!='/'){//这里判断命令不为空是因为 init_attr 用的是空命令。/开头的是 /session, /help 等命令
        printf("%s\n", OH_SLEEP);
        fflush(stdout);
        oh_got_sigint = 0;
        sleep(3);
        if (oh_got_sigint) {//sleep被ctrl+c中断后，如果不检查标志，会继续执行，其不到终止效果
            /* User pressed Ctrl+C during the 3-second wait — abort
             * before sending anything to the LLM backend. */
            sigaction(SIGINT, &sa_old, NULL);
            g_free(cwd_copy);
            g_free(selected_files_copy);
            return;
        }
    }

    PyGILState_STATE gstate = PyGILState_Ensure();

    PyObject *pProcess = PyObject_GetAttrString(py_oh_instance, "process_prompt");
    if (pProcess == NULL) {
        PyErr_Print(); PyErr_Clear();
        PyGILState_Release(gstate);
        sigaction(SIGINT, &sa_old, NULL);
        g_free(cwd_copy);
        g_free(selected_files_copy);
        return;
    }

    /* Py_None fallback for every argument — a NULL argument to
     * Py_BuildValue("O") causes Python 3.13 to return NULL with
     * "SystemError: NULL object passed to Py_BuildValue".  Py_None
     * is always safe. */
    PyObject *pPrompt   = (prompt && prompt[0])
                          ? PyUnicode_FromString(prompt) : Py_None;
    PyObject *pCwd      = cwd        ? PyUnicode_FromString(cwd)        : Py_None;
    PyObject *pSessId   = session_id ? PyUnicode_FromString(session_id) : Py_None;
    PyObject *pSelFiles = selected_files_str
                          ? PyUnicode_FromString(selected_files_str) : Py_None;

    /* Bail if any PyUnicode_FromString failed (returns NULL) on
     * non-NULL input — indicates invalid UTF-8 or OOM. */
    if ((prompt && prompt[0] && !pPrompt) ||
        (cwd && !pCwd) ||
        (session_id && !pSessId) ||
        (selected_files_str && !pSelFiles))
    {
        PyErr_Print(); PyErr_Clear();
        Py_XDECREF(pPrompt); Py_XDECREF(pCwd);
        Py_XDECREF(pSessId); Py_XDECREF(pSelFiles);
        Py_DECREF(pProcess);
        PyGILState_Release(gstate);
        sigaction(SIGINT, &sa_old, NULL);
        g_free(cwd_copy);
        g_free(selected_files_copy);
        return;
    }

    /* Py_BuildValue("O") INCREFs each stored object — no extra
     * INCREF needed (the old code had three stray Py_INCREFs that
     * caused reference leaks). */
    PyObject *pArgs = Py_BuildValue("(OOOO)", pPrompt, pCwd, pSessId, pSelFiles);
    if (pArgs == NULL) {
        PyErr_Print(); PyErr_Clear();
        Py_DECREF(pPrompt); Py_DECREF(pCwd);
        Py_DECREF(pSessId); Py_DECREF(pSelFiles);
        Py_DECREF(pProcess);
        PyGILState_Release(gstate);
        sigaction(SIGINT, &sa_old, NULL);
        g_free(cwd_copy);
        g_free(selected_files_copy);
        return;
    }

    PyObject *pResult = PyObject_Call(pProcess, pArgs, NULL);
    if (PyErr_Occurred()) { PyErr_Print(); PyErr_Clear(); }

    /* process_prompt returns True to continue OH, False to quit */
    int should_continue = 1;
    if (pResult != NULL) {
        should_continue = PyObject_IsTrue(pResult);
    }

    Py_XDECREF(pResult);
    Py_DECREF(pArgs);
    Py_DECREF(pProcess);
    Py_DECREF(pPrompt);
    Py_DECREF(pCwd);
    Py_DECREF(pSessId);
    Py_DECREF(pSelFiles);

    g_free(cwd_copy);
    g_free(selected_files_copy);

    PyGILState_Release(gstate);

    /* Execute any pending bash command queued by Python rfm_bash tool.
     * Must run on GTK main thread (we are on it) so that
     * parse_and_exec_command_in_gtk_thread can drive the search
     * result view update. */
    if (should_continue) {
        rfm_run_pending_bash_command();
    }

    if (should_continue) {
        //ResumeReadInput();
    } else {
        /* /quit: switch back to default bash cmdInterpretor */
        save_current_history();
        snprintf(rfm_historyFile_ParentDirectory, sizeof(rfm_historyFile_ParentDirectory),
                 getenv("HOME"));
        load_history_for_prompt();
        if (Addon_Prompt) { g_free(Addon_Prompt); Addon_Prompt = NULL; }
        current_stdin_cmd_interpretor_pointer = &stdin_cmd_interpretors[0];
        //ResumeReadInput();
    }

    /* Restore rfm's SIG_IGN handler, re-blocking Ctrl+C for the readline
     * prompt (where it would otherwise kill the entire rfm process). */
    sigaction(SIGINT, &sa_old, NULL);
}

/* ── cmdInterpretor definitions ──────────────────────────────────────── */

/* cmdTransformer is NULL — signalling persistent-dialogue mode.
 * customCallBackFunc (oh_process_prompt) is called directly in-process
 * instead of spawning a subprocess. */
const stdin_cmd_interpretor addon_stdin_cmd_interpretors[] = {
    /* Name          activationKey  prompt  cmdTransformer  HistoryFilename    customCallBackFunc */
    {"OpenHarness",  "oh>",         "oh",   NULL,           ".rfm_history_oh", oh_process_prompt},
};

/* ── builtin command "oh": wrapper that switches to cmdInterpretor ─────
 *
 * Parses CLI args (--resume) and switches to the OH
 * persistent-dialogue cmdInterpretor.  Does NOT call rfmOpenHarness.run()
 * directly — instead uses oh_process_prompt for eager init, after which
 * every subsequent prompt stays in OH mode.
 *
 * Click argument parsing is retained: oh_process_prompt forwards parsed
 * args (via _ensure_init_from_cli) to OH's native _parse_oh_args() which
 * reuses the full OH CLI argument definitions. */
static void cmdOpenHarness(wordexp_t *parsed_msg,
                           GString  *readline_result_string_after_file_name_substitution,
                           RFM_ChildAttribs *childAttribs) {
    (void)readline_result_string_after_file_name_substitution;
    (void)childAttribs;

    /* ── Build prompt string directly from remaining args.
     *     Python's process_prompt() uses shlex.split() + _ensure_init_from_cli()
     *     to parse CLI flags (--resume, -c, etc.) — no need to pre-parse in C. ── */
    GString *prompt_buf = g_string_new("");
    for (size_t i = 1; i < parsed_msg->we_wordc; i++) {
        if (g_strcmp0(parsed_msg->we_wordv[i], "--cwd") == 0) {
            g_warning("%s", OH_CWD_WARNING);
            g_string_free(prompt_buf, TRUE);
            return;
        }
        if (i > 1)
            g_string_append_c(prompt_buf, ' ');
        g_string_append(prompt_buf, parsed_msg->we_wordv[i]);
    }

    /* ── Switch to OH cmdInterpretor ──────────────────────────────── */
    save_current_history();
    snprintf(rfm_historyFile_ParentDirectory, sizeof(rfm_historyFile_ParentDirectory),
             addon_resource.addon_dir);
    load_history_for_prompt();
    if (Addon_Prompt) { g_free(Addon_Prompt); Addon_Prompt = NULL; }
    Addon_Prompt = g_strdup("oh");
    current_stdin_cmd_interpretor_pointer = &(addon_stdin_cmd_interpretors[0]);

    /* ── Init: call oh_process_prompt with CLI args as prompt.
     *    Python's process_prompt detects "-c" → continue_session,
     *    "--resume ID" → resume session, empty → eager init. ── */
    {
        RFM_ChildAttribs *init_attrs = calloc(1, sizeof(RFM_ChildAttribs));
        init_attrs->readlineResultString = prompt_buf;  /* hand over ownership */
        oh_process_prompt(init_attrs);
        g_string_free(init_attrs->readlineResultString, TRUE);
    }
}

/* ── check_cmd_interpretor_switch_or_effective_cmd_interpretor ─────────
 *
 * 1. Exact "oh>"        → switch to OpenHarness cmdInterpretor
 * 2. Prefix "oh> text"  → use OH for this one command, strip prefix
 *
 * "oh" / "oh args" are no longer handled here — they are caught by the
 * builtin command "oh" (cmdOpenHarness) which does a persistent switch.
 */
stdin_cmd_interpretor* check_cmd_interpretor_switch_or_effective_cmd_interpretor(
    gchar** readlineResult,
    stdin_cmd_interpretor** effective_cmd_interpretor_pointer,
    gboolean* execInNewTerm,
    gchar** cmd_prompt,
    gchar** addon_dir)
{
    const char *activationKey = addon_stdin_cmd_interpretors[0].activationKey; /* "oh>" */
    int prefix_len = strlen(activationKey);  /* 3 */
    int len = strlen(*readlineResult);

    /* Exact match: "oh>" — switch to OH cmdInterpretor */
    if (g_strcmp0(*readlineResult, activationKey) == 0) {
        save_current_history();
        snprintf(rfm_historyFile_ParentDirectory, sizeof(rfm_historyFile_ParentDirectory),
                 addon_resource.addon_dir);
        load_history_for_prompt();
        g_free(*cmd_prompt);
        *cmd_prompt = strdup("oh");
        /* Eager init: call oh_process_prompt with empty input so
         * "OpenHarness ready (model=…)" prints immediately instea
         * of waiting for the first command at the oh> prompt. */
        {
                RFM_ChildAttribs *init_attrs = calloc(1, sizeof(RFM_ChildAttribs));
                init_attrs->readlineResultString = g_string_new("");
                oh_process_prompt(init_attrs);
                g_string_free(init_attrs->readlineResultString, TRUE);
        }
        return &(addon_stdin_cmd_interpretors[0]);
    }

    /* Prefix match: "oh> prompt text" — use OH for this command */
    if (g_str_has_prefix(*readlineResult, activationKey)) {
        memmove(*readlineResult, *readlineResult + prefix_len, len - prefix_len + 1);
        *effective_cmd_interpretor_pointer = &(addon_stdin_cmd_interpretors[0]);
        setenv("OH_PROMPT", *readlineResult, 1);
        *addon_dir = g_strdup(addon_resource.addon_dir);
        g_free(*cmd_prompt);
        *cmd_prompt = strdup("oh");
        return NULL;
    }

    return NULL;
}

/* ── Toolbar & file menu definitions ────────────────────────────────── */

const char* oh_toolbar_continue[] = { NULL, "oh -c", NULL };
const char* oh_session_list[] = {
    NULL,
    "{ find ~/.openharness/data/memory/ -name '*.md' 2>/dev/null; locate .openharness/data/sessions/ | grep \"\\.json$\"|xargs ls -1t; }"RFM_SearchResultTypeNamePrefix"multitype",
    NULL
};
const char* oh_project_session_list[] = {
    NULL,
    "DIR=\"$HOME/.openharness/data/sessions/$(basename \"$rfm_curPath\")-$(echo -n \"$rfm_curPath\" | sha1sum | cut -c1-12)\"; MEMDIR=\"$HOME/.openharness/data/memory/$(basename \"$rfm_curPath\")-$(echo -n \"$rfm_curPath\" | sha1sum | cut -c1-12)\"; ls -1t \"$MEMDIR\"/*.md || true; { ls -1t \"$DIR\"/session-*.json || true; }"RFM_SearchResultTypeNamePrefix"multitype",
    NULL
};
const char* oh_session_similarity[] = {
    NULL,
    "\"$OH_ADDON_DIR\"/rfmOHsessionSimilarity.sh"RFM_SearchResultTypeNamePrefix"multitype",
    NULL
};

RFM_ToolButton tool_buttons_local[] = {
    /* name            icon  func   RunCmd               SRV   DV   Accel  tooltip              showCondition */
    { "oh -c",         NULL, NULL,  oh_toolbar_continue, TRUE, TRUE, 0,    OH_BUTTON_TOOLTIP,    NULL },
    { OH_SESSION_LIST, NULL, NULL,  oh_session_list,     TRUE, TRUE, 0,    NULL,                 NULL },
    { OH_SESSION_LIST_PROJECT, NULL, NULL, oh_project_session_list, TRUE, TRUE, 0, NULL,          NULL },
    { OH_SESSION_SIMILARITY, NULL, NULL, oh_session_similarity, TRUE, TRUE, 0, NULL,              NULL },
};

const char* oh_show_session_detail[]   = { NULL, "./rfmOHshowSession.sh ", NULL };
const char* oh_resume_session_newTerm[] = { NULL, "$(./rfmOHGetSessionResumeCmdFromSessionJsonFullPath.sh %s) & ", NULL };

#define OH_SESSION_FILENAME_RULE "*/.openharness/data/sessions/*.json"
#define OH_MEMORY_FILENAME_RULE  "*/.openharness/data/memory/*/*.md"

static RFM_MenuItem filemenu_local[] = {
    /* name                      mime root      mime sub  filenameSuffix              searchResultType            func  runCmd                    showCondition */
    {OH_SESSION_DETAIL,          "application", "json",   OH_SESSION_FILENAME_RULE,   NULL,                       NULL, oh_show_session_detail,    NULL },
    {OH_SESSION_RESUME_newTerm,  "application", "json",   OH_SESSION_FILENAME_RULE,   NULL,                       NULL, oh_resume_session_newTerm, NULL },
};

/* ── Search result type ──────────────────────────────────────────────── */

static const char* oh_session_detail_to_json[] = {
    NULL,
    "./rfmOHshowSession.sh %s|./rfmOHsession2md.sh|extractJsonFromMarkdown 0 ",
    NULL
};

static const char* oh_memory_to_json[] = {
    NULL,
    "python3 ./rfmOHmemory2json.py %s ",
    NULL
};

static char* OH_session_list_showColumn[] = {",time,msg,in-tk,out-tk,User",NULL};
static char* OH_memory_list_showColumn[]  = {",time,User",NULL};
RFM_SearchResultType searchresultTypes[] = {
    /* name                      ProcessingFunc                           showcol                        seperator  cmdTemplate                 desc */
    { OH_SESSION_FILENAME_RULE,  ProcessJsonInCmdOutputFromSearchResult,  OH_session_list_showColumn,    NULL,      oh_session_detail_to_json,   "" },
    { OH_MEMORY_FILENAME_RULE,   ProcessJsonInCmdOutputFromSearchResult,  OH_memory_list_showColumn,     NULL,      oh_memory_to_json,           "" },
};

RFM_builtinCMD builtinCMD_local[] = {
    {"oh", cmdOpenHarness, OH_NAME},
};

/* ── rfm_local_enter / rfm_local_leave ──────────────────────────────── */

void rfm_local_enter(char *Addon_dir) {
    fprintf(stderr, "OpenHarness addon loaded from %s. Note that session json files are matched with %s in session lists here, which  might be different from the env var OPENHARNESS_CONFIG_DIR and OPENHARNESS_DATA_DIR\n", Addon_dir, OH_SESSION_FILENAME_RULE);
    addon_resource.addon_dir = strdup(Addon_dir);
    setenv("OH_ADDON_DIR", Addon_dir, 1);

    /* Wire up RunCmd arrays with stdin interpreter name */
    oh_toolbar_continue[0]         = stdin_cmd_interpretors[0].name;
    oh_session_list[0]             = stdin_cmd_interpretors[0].name;
    oh_project_session_list[0]     = stdin_cmd_interpretors[0].name;
    oh_session_similarity[0]       = stdin_cmd_interpretors[0].name;
    oh_show_session_detail[0]      = stdin_cmd_interpretors[0].name;
    oh_session_detail_to_json[0]   = stdin_cmd_interpretors[0].name;
    oh_memory_to_json[0]           = stdin_cmd_interpretors[0].name;
    oh_resume_session_newTerm[0]   = stdin_cmd_interpretors[0].name;

    addon_resource.stdin_cmd_interpretors = addon_stdin_cmd_interpretors;
    addon_resource.stdin_cmd_interpretors_array_size = G_N_ELEMENTS(addon_stdin_cmd_interpretors);
    addon_resource.file_menuitem_definitions_local = filemenu_local;
    addon_resource.file_menuitem_definitions_local_array_size = G_N_ELEMENTS(filemenu_local);
    addon_resource.toolbar_button_definitions_local = tool_buttons_local;
    addon_resource.toolbar_button_definitions_local_array_size = G_N_ELEMENTS(tool_buttons_local);
    addon_resource.searchresulttypes = searchresultTypes;
    addon_resource.searchresulttypes_array_size = G_N_ELEMENTS(searchresultTypes);

    /* Register cmdInterpretor */
    addon_resource.check_cmd_interpretor_switch_or_effective_cmd_interpretor =
        check_cmd_interpretor_switch_or_effective_cmd_interpretor;

    /* Register builtin "oh" command (wraps cmdInterpretor switch) */
    addon_resource.builtinCMD_definitions_local = builtinCMD_local;
    addon_resource.builtinCMD_definitions_local_array_size = G_N_ELEMENTS(builtinCMD_local);
}

void rfm_local_leave() {
    fprintf(stderr, "rfm_local_leave: OpenHarness addon unloading from %s\n",
            addon_resource.addon_dir);
    remove_toolbar_buttons(&(addon_resource.tool_bar_buttons_local),
                          addon_resource.toolbar_button_definitions_local_array_size);
    free(addon_resource.addon_dir);
    addon_resource.addon_dir = NULL;
}
