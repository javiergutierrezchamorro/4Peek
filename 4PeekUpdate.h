#pragma once
#ifndef _4PEEK_UPDATE_H_
#define _4PEEK_UPDATE_H_
#include <windows.h>

#define WM_APP_UPDATE_DONE (WM_APP + 20)

/* A check runs on a worker and posts WM_APP_UPDATE_DONE to the tray window.
   wParam = manual (1/0); lParam = server answered (1/0). */
void UpdateSetNotifyWindow(HWND hwnd);
BOOL UpdateStart(BOOL manual);
BOOL UpdateIsRunning();
BOOL UpdateHasStagedUpdate();
const WCHAR* UpdateGetResult();
ULONGLONG UpdateLastCheckTime();
BOOL UpdateAutoDue();
void UpdateNoteCheckDone(BOOL serverAnswered); /* UI thread */

/* Called before creating any window. A staged executable is applied with
   rollback; after a successful swap, restart the new image and exit old. */
void UpdateApplyStaged();
BOOL UpdateRestartIfApplied();

#endif
