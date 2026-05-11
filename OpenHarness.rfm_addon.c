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
extern void CancelReadInput(RFM_ChildAttribs *childAttribs);
extern void ResumeReadInput();

#ifdef rfmChinese
   #define OH_BUTTON_NAME "OpenHarness AI"
   #define OH_BUTTON_TOOLTIP "启动 OpenHarness AI 连续对话"
#else
   #define OH_BUTTON_NAME "OpenHarness"
   #define OH_BUTTON_TOOLTIP "Start OpenHarness continuous conversation"
#endif

RFM_ADDON_RESOURCE_TYPE addon_resource = {0};
const enum RFM_ADDON_TYPE addon_type = Global;

/* ── Python embedding state ─────────────────────────────────────────── */
static PyObject *py_oh_module = NULL;
static PyObject *py_oh_instance = NULL;

/* ── Toolbar button callback ────────────────────────────────────────── */
static void oh_toolbar_button_func(struct RFM_ToolButton *button) {
    /* Called from GTK main thread when user clicks the "OpenHarness" toolbar button.
     * Acquires Python GIL and starts a continuous OH conversation.
     * The conversation runs in-process, reading from stdin / writing to stdout.
     * User types /quit or /exit to return to rfm. */

    if (!Py_IsInitialized()) {
        g_warning("OpenHarness: Python not initialized. Run 'py' command first.");
        return;
    }

    PyGILState_STATE gstate = PyGILState_Ensure();

    /* ── ensure module is loaded ─────────────────────────────────── */
    if (py_oh_module == NULL) {
        /* Add addon_dir to sys.path so rfmOpenHarness.py is found */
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

    /* ── init runtime (once) ─────────────────────────────────────── */
    {
        PyObject *pInit = PyObject_GetAttrString(py_oh_instance, "init");
        if (pInit == NULL) {
            PyErr_Print(); PyErr_Clear();
            PyGILState_Release(gstate);
            return;
        }
        const char *cur_path = getenv("PWD");
        if (!cur_path) cur_path = getenv("HOME");
        if (!cur_path) cur_path = "/";
        PyObject *pArgs = Py_BuildValue("(sOOOO)", cur_path,
                                         Py_None, Py_None, Py_None, Py_None);
        PyObject *pResult = PyObject_Call(pInit, pArgs, NULL);
        if (PyErr_Occurred()) { PyErr_Print(); PyErr_Clear(); }
        Py_XDECREF(pResult);
        Py_XDECREF(pArgs);
        Py_DECREF(pInit);
    }

    /* ── set rfm state (empty selection for toolbar invocation) ──── */
    {
        PyObject *pyEmpty = PyList_New(0);
        PyObject *pSetState = PyObject_GetAttrString(py_oh_instance, "set_rfm_state");
        if (pSetState != NULL) {
            const char *cur_path = getenv("PWD");
            if (!cur_path) cur_path = getenv("HOME");
            if (!cur_path) cur_path = "/";
            PyObject *pArgs = Py_BuildValue("(sO)", cur_path, pyEmpty);
            PyObject *pResult = PyObject_Call(pSetState, pArgs, NULL);
            if (PyErr_Occurred()) { PyErr_Print(); PyErr_Clear(); }
            Py_XDECREF(pResult);
            Py_XDECREF(pArgs);
            Py_DECREF(pSetState);
        } else { PyErr_Print(); PyErr_Clear(); }
        Py_DECREF(pyEmpty);
    }

    if (button) CancelReadInput(NULL);//button 为NULL表示从 oh builtin cmd -> cmdOpenHarness 这边调用.
    /* ── start continuous conversation (blocking) ────────────────── */
    {
        PyObject *pAsk = PyObject_GetAttrString(py_oh_instance, "ask");
        if (pAsk != NULL) {
            /* prompt="" and continuous=TRUE → enters REPL loop until /quit */
            PyObject *pArgs = Py_BuildValue("(si)", "", 1);
            PyObject *pResult = PyObject_Call(pAsk, pArgs, NULL);
            if (PyErr_Occurred()) { PyErr_Print(); PyErr_Clear(); }
            Py_XDECREF(pResult);
            Py_XDECREF(pArgs);
            Py_DECREF(pAsk);
        } else { PyErr_Print(); PyErr_Clear(); }
    }

    PyGILState_Release(gstate);
    if (button) ResumeReadInput();
}

static void cmdOpenHarness(wordexp_t * parsed_msg, GString* readline_result_string_after_file_name_substitution, RFM_ChildAttribs* childAttribs){
    oh_toolbar_button_func(NULL);
}

/* ── Toolbar button definition ──────────────────────────────────────── */
RFM_ToolButton tool_buttons_local[] = {
    /* name            icon  func                       RunCmd  SRV    DV    Accel  tooltip               showCondition */
    { OH_BUTTON_NAME,  NULL, oh_toolbar_button_func,    NULL,   TRUE,  TRUE, 0,     OH_BUTTON_TOOLTIP,     NULL },
};

RFM_builtinCMD builtinCMD_local[] = {
         {"oh",  cmdOpenHarness,     "OpenHarness AI agent"},
};

/* ── rfm_local_enter / rfm_local_leave ──────────────────────────────── */

void rfm_local_enter(char *Addon_dir) {
    fprintf(stderr, "rfm_local_enter: OpenHarness addon loaded from %s\n", Addon_dir);
    addon_resource.addon_dir = strdup(Addon_dir);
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
