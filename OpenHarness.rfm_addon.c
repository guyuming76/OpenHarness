#include <gtk/gtk.h>
#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#define PY_SSIZE_T_CLEAN
#include <Python.h>
#include <rfm_addon.h>

extern void add_toolbar_buttons(GtkWidget ***buttons, const RFM_ToolButton button_definitions[], const size_t size);
extern void remove_toolbar_buttons(GtkWidget ***buttons, const size_t size);
extern const stdin_cmd_interpretor stdin_cmd_interpretors[];
extern int ProcessJsonInCmdOutputFromSearchResult(CALLER_OWN gchar *oneline, gboolean new_search, const char** cmdtemplate, const RFM_FileAttributes* fileAttributes, RFM_ChildAttribs* child_attribs);
//extern void CancelReadInput(RFM_ChildAttribs *childAttribs);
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

///* ── Toolbar button callback ────────────────────────────────────────── */
//static void oh_toolbar_button_func(struct RFM_ToolButton *button) {
//    /* Placeholder — logic moved to cmdOpenHarness. */
//}

static void cmdOpenHarness(wordexp_t *parsed_msg, GString* readline_result_string_after_file_name_substitution, RFM_ChildAttribs* childAttribs) {
    /* Run OpenHarness from rfm builtin command "oh".
     * Passes all raw arguments through to Python — arg parsing is handled
     * by rfmOpenHarness.run() which mirrors the full OH CLI argument set. */

    if (!Py_IsInitialized()) {
        g_warning("OpenHarness: Python not initialized. Run 'py' command first.");
        return;
    }

    PyGILState_STATE gstate = PyGILState_Ensure();

    /* ── ensure module is loaded ─────────────────────────────────── */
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
            return;
        }
    }

    /* ── ensure instance ─────────────────────────────────────────── */
    if (py_oh_instance == NULL) {
        PyObject *get_inst = PyObject_GetAttrString(py_oh_module, "get_instance");
        if (get_inst == NULL) {
            PyErr_Print(); PyErr_Clear();
            PyGILState_Release(gstate);
            return;
        }
        py_oh_instance = PyObject_CallObject(get_inst, NULL);
        Py_DECREF(get_inst);
        if (py_oh_instance == NULL) {
            PyErr_Print(); PyErr_Clear();
            PyGILState_Release(gstate);
            return;
        }
    }

    /* ── Build Python list of args (skip we_wordv[0] == "oh") ────── */
    /* Also check childAttribs->env for cwd / session-id to inject --cwd / --resume */
    gchar *cwd_value = NULL;
    gchar *session_id_value = NULL;
    if (childAttribs && childAttribs->env) {
        for (gchar **envp = childAttribs->env; *envp != NULL; envp++) {
            if (g_str_has_prefix(*envp, "cwd=")) {
                cwd_value = *envp + 4;
            } else if (g_str_has_prefix(*envp, "session-id=")) {
                session_id_value = *envp + 11;
            }
        }
    }

    int extra_args = 0;
    if (cwd_value)       extra_args += 2;  /* --cwd <value> */
    if (session_id_value) extra_args += 2; /* --resume <value> */

    int base_argc = parsed_msg->we_wordc > 0 ? (int)(parsed_msg->we_wordc) - 1 : 0;
    PyObject *py_args = PyList_New(base_argc + extra_args);
    int idx = 0;

    for (size_t i = 1; i < parsed_msg->we_wordc; i++) {
        PyList_SET_ITEM(py_args, idx++, PyUnicode_FromString(parsed_msg->we_wordv[i]));
    }

    if (cwd_value) {
        PyList_SET_ITEM(py_args, idx++, PyUnicode_FromString("--cwd"));
        PyList_SET_ITEM(py_args, idx++, PyUnicode_FromString(cwd_value));
    }
    if (session_id_value) {
        PyList_SET_ITEM(py_args, idx++, PyUnicode_FromString("--resume"));
        PyList_SET_ITEM(py_args, idx++, PyUnicode_FromString(session_id_value));
    }

    /* ── Call rfmOpenHarness.run(args) ───────────────────────────── */
    PyObject *pRun = PyObject_GetAttrString(py_oh_instance, "run");
    if (pRun != NULL) {
        PyObject *pArgs = Py_BuildValue("(O)", py_args);
        PyObject *pResult = PyObject_Call(pRun, pArgs, NULL);
        if (PyErr_Occurred()) { PyErr_Print(); PyErr_Clear(); }
        Py_XDECREF(pResult);
        Py_XDECREF(pArgs);
        Py_DECREF(pRun);
    } else {
        PyErr_Print(); PyErr_Clear();
    }

    Py_DECREF(py_args);
    PyGILState_Release(gstate);
}

//目前rfm里面还不支持RunCmd里面放builtin cmd.
const char* oh_builtin_cmd[] = { NULL, "oh -c", NULL };
const char* oh_session_list[] = {NULL, "locate .openharness/data/sessions/|grep \".json\"|xargs ls -lt --time-style=full-iso | awk -v OFS=\"$RFM_SearchResultColumnSeperator\" '{print $9,$6}'"RFM_SearchResultTypeNamePrefix"multitype",NULL};
/* ── Toolbar button definition ──────────────────────────────────────── */
RFM_ToolButton tool_buttons_local[] = {
    /* name            icon  func                       RunCmd  SRV    DV    Accel  tooltip               showCondition */
    { OH_NAME,         NULL, NULL,            oh_builtin_cmd,   TRUE,  TRUE, 0,     OH_BUTTON_TOOLTIP,     NULL },
    { OH_SESSION_LIST, NULL, NULL,            oh_session_list,  TRUE,  TRUE, 0,     NULL,                  NULL },
};

const char* oh_show_session_detail[] = {NULL, "./rfmOHshowSession.sh ",NULL};
//rfmOHGetSessionResumeCmdFromSessionJsonFullPath.sh, 根据选择的oh session json文件完整路径, 得到 oh --cwd 从%s获得的项目目录 --resume 从%s获得的sessionid, 生成 oh --cwd xxx --resume sessionid 后，因为命令后&，新终端打开，不会执行内置oh命令，要保证openharness 安装 oh命令可用
const char* oh_resume_session_newTerm[] = {NULL,"$(./rfmOHGetSessionResumeCmdFromSessionJsonFullPath.sh %s) & ",NULL};
const char* oh_resume_session[] = {NULL,"oh",NULL};//这里调用的是下面定义builtin cmd oh
#define OH_SESSION_FILENAME_RULE "*/.openharness/data/sessions/*.json"
static RFM_MenuItem filemenu_local[] = {
   /* name                    mime root     mime sub type       filenameSuffix             searchResultType      func         runCmd                        showCondition   */
   {OH_SESSION_DETAIL,       "application","json",              OH_SESSION_FILENAME_RULE,      NULL,               NULL,       oh_show_session_detail,       NULL },
   {OH_SESSION_RESUME_newTerm,"application","json",             OH_SESSION_FILENAME_RULE,      NULL,               NULL,       oh_resume_session_newTerm,    NULL },
//在 oh_resume_session_newTerm 中，不需要查询结果页面提供的cwd和session-id字段，而是命令自己从session json文件中取，所以就不限定特定 searchResultType下显示，只限定filenameSuffix规范
   {OH_SESSION_RESUME,       "application","json",              OH_SESSION_FILENAME_RULE, OH_SESSION_FILENAME_RULE,NULL,       oh_resume_session,            NULL },
};

RFM_builtinCMD builtinCMD_local[] = {
         {"oh",  cmdOpenHarness,     OH_NAME},
};

static const char* oh_session_detail_to_json[]={ NULL,"./rfmOHshowSession.sh %s|./rfmOHsession2md.sh|extractJsonFromMarkdown 0 ",NULL};
RFM_SearchResultType searchresultTypes[] = {
//name	                      SearchResultLineProcessingFunc                  showcolumn     SearchResultColumnSeperator  cmdTemplate                                Description
{ OH_SESSION_FILENAME_RULE,   ProcessJsonInCmdOutputFromSearchResult,           NULL,          NULL,                       oh_session_detail_to_json,                    "" },
};

/* ── rfm_local_enter / rfm_local_leave ──────────────────────────────── */

void rfm_local_enter(char *Addon_dir) {
    fprintf(stderr, "rfm_local_enter: OpenHarness addon loaded from %s\n", Addon_dir);
    addon_resource.addon_dir = strdup(Addon_dir);
    oh_builtin_cmd[0] = stdin_cmd_interpretors[0].name;//stdin_cmd_interpretors 中没有专门针对builtin cmd的项，用default代替，因为parse_and_exec_builtin_cmd 会执行在前面
    oh_session_list[0] = stdin_cmd_interpretors[0].name;
    oh_show_session_detail[0] = stdin_cmd_interpretors[0].name;
    oh_session_detail_to_json[0] = stdin_cmd_interpretors[0].name;
    oh_resume_session_newTerm[0] = stdin_cmd_interpretors[0].name;
    oh_resume_session[0] = stdin_cmd_interpretors[0].name;
    addon_resource.file_menuitem_definitions_local = filemenu_local;
    addon_resource.file_menuitem_definitions_local_array_size = G_N_ELEMENTS(filemenu_local);
    addon_resource.toolbar_button_definitions_local = tool_buttons_local;
    addon_resource.toolbar_button_definitions_local_array_size = G_N_ELEMENTS(tool_buttons_local);
    addon_resource.builtinCMD_definitions_local = builtinCMD_local;
    addon_resource.builtinCMD_definitions_local_array_size = G_N_ELEMENTS(builtinCMD_local);
    addon_resource.searchresulttypes = searchresultTypes;
    addon_resource.searchresulttypes_array_size = G_N_ELEMENTS(searchresultTypes);
}

void rfm_local_leave() {
    fprintf(stderr, "rfm_local_leave: OpenHarness addon unloading from %s\n",
            addon_resource.addon_dir);

    /* Shutdown OpenHarness runtime if active */
    if (Py_IsInitialized() && py_oh_instance != NULL) {
        PyGILState_STATE gstate = PyGILState_Ensure();
        PyObject *pShutdown = PyObject_GetAttrString(py_oh_instance, "shutdown");
        if (pShutdown != NULL) {
            PyObject *pResult = PyObject_CallObject(pShutdown, NULL);
            if (PyErr_Occurred()) { PyErr_Print(); PyErr_Clear(); }
            Py_XDECREF(pResult);
            Py_DECREF(pShutdown);
        } else { PyErr_Print(); PyErr_Clear(); }
        Py_XDECREF(py_oh_instance);
        py_oh_instance = NULL;
        Py_XDECREF(py_oh_module);
        py_oh_module = NULL;
        PyGILState_Release(gstate);
    }
}
