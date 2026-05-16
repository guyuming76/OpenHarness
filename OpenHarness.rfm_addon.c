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
   #define OH_SESSION_DETAIL "OpenHarness 会话详情"
   #define OH_SESSION_RESUME "OpenHarness 会话延续"
   #define OH_SESSION_RESUME_newTerm "OpenHarness 会话延续(新终端窗口)"
#else
   #define OH_NAME "OpenHarness AI"
   #define OH_BUTTON_TOOLTIP "Start OpenHarness continuous conversation"
   #define OH_SESSION_LIST "OpenHarness session list"
   #define OH_SESSION_DETAIL "OpenHarness session detail"
   #define OH_SESSION_RESUME "OpenHarness session resume"
   #define OH_SESSION_RESUME_newTerm "OpenHarness session resume in new term"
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

/* SIGINT handler that sets Python's interrupt flag.  This causes
 * KeyboardInterrupt to be raised in Python code at the next interpreter
 * check, allowing asyncio to cancel the current operation gracefully
 * instead of killing the entire rfm process. */
static void oh_sigint_handler(int sig) {
    (void)sig;
    if (Py_IsInitialized())
        PyErr_SetInterrupt();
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

    /* Extract cwd / session-id from childAttribs->env */
    const char *cwd = NULL;
    const char *session_id = NULL;
    if (childAttribs && childAttribs->env) {
        for (gchar **envp = childAttribs->env; *envp != NULL; envp++) {
            if (g_str_has_prefix(*envp, "cwd="))
                cwd = *envp + 4;
            else if (g_str_has_prefix(*envp, "session-id="))
                session_id = *envp + 11;
        }
    }

    PyGILState_STATE gstate = PyGILState_Ensure();

    PyObject *pProcess = PyObject_GetAttrString(py_oh_instance, "process_prompt");
    if (pProcess == NULL) {
        PyErr_Print(); PyErr_Clear();
        PyGILState_Release(gstate);
        sigaction(SIGINT, &sa_old, NULL);
        return;
    }

    PyObject *pPrompt  = PyUnicode_FromString(prompt);
    PyObject *pCwd     = cwd        ? PyUnicode_FromString(cwd)        : Py_None;
    PyObject *pSessId  = session_id ? PyUnicode_FromString(session_id) : Py_None;

    Py_INCREF(pCwd);
    Py_INCREF(pSessId);
    PyObject *pArgs = Py_BuildValue("(OOO)", pPrompt, pCwd, pSessId);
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

    PyGILState_Release(gstate);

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

/* ── check_cmd_interpretor_switch_or_effective_cmd_interpretor ─────────
 *
 * 1. Exact "oh>"        → switch to OpenHarness cmdInterpretor
 * 2. Prefix "oh> text"  → use OH for this command, strip prefix
 * 3. "oh" / "oh args"   → backward compat for toolbar buttons / file menu
 *    that previously used builtin "oh" command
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
                RFM_ChildAttribs init_attrs = {0};
                init_attrs.readlineResultString = g_string_new("");
                oh_process_prompt(&init_attrs);
                g_string_free(init_attrs.readlineResultString, TRUE);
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

    /* Backward compat: "oh" or "oh args" (from toolbar buttons / file menu).
     * The old builtin "oh" command received word-expanded args.
     * We pass everything after "oh" as the prompt; Python handles parsing. */
    if (g_strcmp0(*readlineResult, "oh") == 0) {
        *effective_cmd_interpretor_pointer = &(addon_stdin_cmd_interpretors[0]);
        setenv("OH_PROMPT", "", 1);
        *addon_dir = g_strdup(addon_resource.addon_dir);
        g_free(*cmd_prompt);
        *cmd_prompt = strdup("oh");
        return NULL;
    }
    if (g_str_has_prefix(*readlineResult, "oh ")) {
        memmove(*readlineResult, *readlineResult + 3, len - 3 + 1);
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

const char* oh_toolbar_continue[] = { NULL, "oh> -c", NULL };
const char* oh_session_list[] = {
    NULL,
    "locate .openharness/data/sessions/|grep \"\\.json\"|xargs ls -lt --time-style=full-iso | awk -v OFS=\"$RFM_SearchResultColumnSeperator\" '{print $9,$6}'"RFM_SearchResultTypeNamePrefix"multitype",
    NULL
};

RFM_ToolButton tool_buttons_local[] = {
    /* name            icon  func   RunCmd               SRV   DV   Accel  tooltip              showCondition */
    { OH_NAME,         NULL, NULL,  oh_toolbar_continue, TRUE, TRUE, 0,    OH_BUTTON_TOOLTIP,    NULL },
    { OH_SESSION_LIST, NULL, NULL,  oh_session_list,     TRUE, TRUE, 0,    NULL,                 NULL },
};

const char* oh_show_session_detail[]   = { NULL, "./rfmOHshowSession.sh ", NULL };
const char* oh_resume_session_newTerm[] = { NULL, "$(./rfmOHGetSessionResumeCmdFromSessionJsonFullPath.sh %s) & ", NULL };
const char* oh_resume_session[]         = { NULL, "oh>", NULL };

#define OH_SESSION_FILENAME_RULE "*/.openharness/data/sessions/*.json"
static RFM_MenuItem filemenu_local[] = {
    /* name                      mime root      mime sub  filenameSuffix              searchResultType            func  runCmd                    showCondition */
    {OH_SESSION_DETAIL,          "application", "json",   OH_SESSION_FILENAME_RULE,   NULL,                       NULL, oh_show_session_detail,    NULL },
    {OH_SESSION_RESUME_newTerm,  "application", "json",   OH_SESSION_FILENAME_RULE,   NULL,                       NULL, oh_resume_session_newTerm, NULL },
    {OH_SESSION_RESUME,          "application", "json",   OH_SESSION_FILENAME_RULE,   OH_SESSION_FILENAME_RULE,   NULL, oh_resume_session,         NULL },
};

/* ── Search result type ──────────────────────────────────────────────── */

static const char* oh_session_detail_to_json[] = {
    NULL,
    "./rfmOHshowSession.sh %s|./rfmOHsession2md.sh|extractJsonFromMarkdown 0 ",
    NULL
};

RFM_SearchResultType searchresultTypes[] = {
    /* name                      ProcessingFunc                           showcol  seperator  cmdTemplate                 desc */
    { OH_SESSION_FILENAME_RULE,  ProcessJsonInCmdOutputFromSearchResult,  NULL,    NULL,      oh_session_detail_to_json,   "" },
};

/* ── rfm_local_enter / rfm_local_leave ──────────────────────────────── */

void rfm_local_enter(char *Addon_dir) {
    fprintf(stderr, "rfm_local_enter: OpenHarness addon loaded from %s\n", Addon_dir);
    addon_resource.addon_dir = strdup(Addon_dir);

    /* Wire up RunCmd arrays with stdin interpreter name */
    oh_toolbar_continue[0]         = stdin_cmd_interpretors[0].name;
    oh_session_list[0]             = stdin_cmd_interpretors[0].name;
    oh_show_session_detail[0]      = stdin_cmd_interpretors[0].name;
    oh_session_detail_to_json[0]   = stdin_cmd_interpretors[0].name;
    oh_resume_session_newTerm[0]   = stdin_cmd_interpretors[0].name;
    oh_resume_session[0]           = stdin_cmd_interpretors[0].name;

    addon_resource.file_menuitem_definitions_local = filemenu_local;
    addon_resource.file_menuitem_definitions_local_array_size = G_N_ELEMENTS(filemenu_local);
    addon_resource.toolbar_button_definitions_local = tool_buttons_local;
    addon_resource.toolbar_button_definitions_local_array_size = G_N_ELEMENTS(tool_buttons_local);
    addon_resource.searchresulttypes = searchresultTypes;
    addon_resource.searchresulttypes_array_size = G_N_ELEMENTS(searchresultTypes);

    /* Register cmdInterpretor */
    addon_resource.check_cmd_interpretor_switch_or_effective_cmd_interpretor =
        check_cmd_interpretor_switch_or_effective_cmd_interpretor;

    /* Note: no builtinCMD — OH uses the cmdInterpretor mechanism exclusively. */
}

void rfm_local_leave() {
    fprintf(stderr, "rfm_local_leave: OpenHarness addon unloading from %s\n",
            addon_resource.addon_dir);
    remove_toolbar_buttons(&(addon_resource.tool_bar_buttons_local),
                          addon_resource.toolbar_button_definitions_local_array_size);
    free(addon_resource.addon_dir);
    addon_resource.addon_dir = NULL;
}
