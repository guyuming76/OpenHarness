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
//extern void CancelReadInput(RFM_ChildAttribs *childAttribs);
//extern void ResumeReadInput();

#ifdef rfmChinese
   #define OH_NAME "OpenHarness 智能体"
   #define OH_BUTTON_TOOLTIP "启动 OpenHarness AI 连续对话"
#else
   #define OH_NAME "OpenHarness AI"
   #define OH_BUTTON_TOOLTIP "Start OpenHarness continuous conversation"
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
    PyObject *py_args = PyList_New(parsed_msg->we_wordc > 0 ? parsed_msg->we_wordc - 1 : 0);
    for (size_t i = 1; i < parsed_msg->we_wordc; i++) {
        PyList_SET_ITEM(py_args, i - 1, PyUnicode_FromString(parsed_msg->we_wordv[i]));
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
/* ── Toolbar button definition ──────────────────────────────────────── */
RFM_ToolButton tool_buttons_local[] = {
    /* name            icon  func                       RunCmd  SRV    DV    Accel  tooltip               showCondition */
    { OH_NAME,         NULL, NULL,            oh_builtin_cmd,   TRUE,  TRUE, 0,     OH_BUTTON_TOOLTIP,     NULL },
};

RFM_builtinCMD builtinCMD_local[] = {
         {"oh",  cmdOpenHarness,     OH_NAME},
};

/* ── rfm_local_enter / rfm_local_leave ──────────────────────────────── */

void rfm_local_enter(char *Addon_dir) {
    fprintf(stderr, "rfm_local_enter: OpenHarness addon loaded from %s\n", Addon_dir);
    addon_resource.addon_dir = strdup(Addon_dir);
    oh_builtin_cmd[0] = stdin_cmd_interpretors[0].name;//stdin_cmd_interpretors 中没有专门针对builtin cmd的项，用default代替，因为parse_and_exec_builtin_cmd 会执行在前面
    addon_resource.toolbar_button_definitions_local = tool_buttons_local;
    addon_resource.toolbar_button_definitions_local_array_size = G_N_ELEMENTS(tool_buttons_local);
    addon_resource.builtinCMD_definitions_local = builtinCMD_local;
    addon_resource.builtinCMD_definitions_local_array_size = G_N_ELEMENTS(builtinCMD_local);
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
