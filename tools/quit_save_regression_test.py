#!/usr/bin/env python3
"""Exercise the actual title and close-dialog handlers with a simulated ImGui."""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile
from voxel_regression_test import function

ROOT = Path(__file__).resolve().parent.parent
source = (ROOT / 'port/port_imgui_menu.cpp').read_text()
bios = (ROOT / 'port/port_bios.c').read_text()
saves = (ROOT / 'port/port_imgui_saves_tab.inc').read_text()
f5 = bios.split('if (e.key.key == SDLK_F5) {', 1)[1].split('continue;', 1)[0]
assert 'if (!Port_QuickSave())' in f5 and 'Port_QuickSave_LastSaveError()' in f5
assert 'DoQuitToTitle(true)' in saves and 'Port_QuickSave_IsMemoryOnly(s)' in saves

fixture = '''#include <cassert>
#include <algorithm>
#include <cstdio>
#include <cstring>
struct ImVec2 { float x,y; ImVec2(float a,float b):x(a),y(b){} };
constexpr int ImGuiCond_Always=1;
constexpr int ImGuiWindowFlags_AlwaysAutoResize=1, ImGuiWindowFlags_NoCollapse=2;
static bool saveOk, open, toggled, toasted, errorShown;
static bool confirmQuit=true, inFrame=false;
static bool sQuitModalArmed=false, sQuitModalConfirmed=false;
static int task=-1, attempts=0;
static const char* click="Save & Quit";
static const char* failureReason="A scripted object is active.";
static bool Port_Config_CoopP2JoinEnabled() { return false; }
static int Port_Coop_IsP2Active() { return 0; }
static bool Port_Config_GetConfirmQuit() { return confirmQuit; }
static int Port_QuickSave_SaveBeforeQuit() { ++attempts; return saveOk; }
static const char* Port_QuickSave_LastSaveError() { return failureReason; }
static void Port_DebugMenu_ToastFromExternal(const char* text) {
    assert(!std::strcmp(text, failureReason));
    toasted=true;
}
static void SetTask(unsigned int value) { task=value; }
static void Port_DebugMenu_Toggle() { toggled=true; }
struct ImGuiViewport { ImVec2 WorkSize{240,160}; ImVec2 GetCenter() const { return ImVec2(0,0); } };
namespace ImGui {
static ImGuiViewport viewport;
struct Style { ImVec2 FramePadding{4,4}, ItemSpacing{6,4}, WindowPadding{6,6}, DisplaySafeAreaPadding{2,2}; };
static Style GetStyle() { return {}; }
static ImVec2 CalcTextSize(const char* label) { return ImVec2(std::strlen(label)*10.0f,20); }
static float GetFontSize() { return 20; }
static float GetCursorPosX() { return 0; }
static void PushTextWrapPos(float) {}
static void PopTextWrapPos() {}
static ImGuiViewport* GetMainViewport() { return &viewport; }
static void OpenPopup(const char*) { open=true; }
static bool IsPopupOpen(const char*) { assert(inFrame); return open; }
static void SetNextWindowPos(ImVec2,int,ImVec2) {}
static bool BeginPopupModal(const char*,void*,int) { return open; }
static void TextUnformatted(const char* text) { if (!std::strcmp(text,failureReason)) errorShown=true; }
static void TextWrapped(const char*) {}
static void TextWrapped(const char*, const char* msg) { errorShown=!std::strcmp(msg, failureReason); }
static void Separator() {}
static void Spacing() {}
static bool Button(const char* text) { return !std::strcmp(text,click); }
static void CloseCurrentPopup() { open=false; }
static void SameLine() {}
static void EndPopup() {}
}
'''
for signature in ('static void DoQuitToTitle(bool saveFirst) {',
                  'extern "C" void Port_ImGui_RequestQuitModal(void) {',
                  'static void DrawQuitModal(void) {'):
    fixture += function(source, signature) + '\n'
fixture += '''
static void Render() {
    inFrame=true;
    DrawQuitModal();
    inFrame=false;
}
int main() {
    DoQuitToTitle(true);
    assert(task==-1 && !toggled && toasted && attempts==1);
    toasted=false;
    Port_ImGui_RequestQuitModal();
    Port_ImGui_RequestQuitModal();
    Render();
    assert(!sQuitModalConfirmed && open && toasted && attempts==2);
    // SDL can dispatch a second request between frames after a failed save.
    assert(sQuitModalArmed);
    Port_ImGui_RequestQuitModal();
    click="";
    Render();
    assert(!sQuitModalConfirmed && open && errorShown && attempts==2);
    click="Cancel";
    Render();
    assert(!sQuitModalConfirmed && !open);
    // A disk failure can be retried without leaving the dialog.
    errorShown=false;
    failureReason="Write failed. Check free space and folder permissions.";
    click="Save & Quit";
    Port_ImGui_RequestQuitModal();
    Render();
    assert(!sQuitModalConfirmed && open && !errorShown && attempts==3);
    saveOk=true;
    Render();
    assert(sQuitModalConfirmed && !open && errorShown && attempts==4);
    DoQuitToTitle(true);
    assert(task==0 && toggled && attempts==5);
    sQuitModalConfirmed=false;
    Port_ImGui_RequestQuitModal();
    click="Quit Without Saving";
    Render();
    assert(sQuitModalConfirmed && !open && attempts==5);
    task=-1;
    DoQuitToTitle(false);
    assert(task==0 && attempts==5);
    sQuitModalConfirmed=false;
    confirmQuit=false;
    Port_ImGui_RequestQuitModal();
    assert(sQuitModalConfirmed && !open && attempts==5);
}
'''
with tempfile.TemporaryDirectory(prefix='tmc-quit-save-') as directory:
    tmp = Path(directory)
    (tmp / 'test.cpp').write_text(fixture)
    compiler = shlex.split(os.environ.get('CXX', 'c++'))
    subprocess.run(compiler + ['-std=c++17', str(tmp / 'test.cpp'), '-o', str(tmp / 'test')], check=True)
    subprocess.run([str(tmp / 'test')], cwd=tmp, check=True)
print('quit-save failure handling: PASS')
