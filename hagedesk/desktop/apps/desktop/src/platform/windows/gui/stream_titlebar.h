/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-06
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _STREAM_TITLEBAR_H_
#define _STREAM_TITLEBAR_H_

#include <slint.h>

namespace crossdesk {

namespace ui {
class MainWindow;
class StreamWindow;
}

bool ConfigureWindowsStreamTitlebar(const slint::ComponentHandle<ui::StreamWindow>& stream);
void RefreshWindowsStreamTitlebarTheme(const slint::ComponentHandle<ui::StreamWindow>& stream);
bool ConfigureWindowsMainTitlebar(const slint::ComponentHandle<ui::MainWindow>& main);
void RefreshWindowsMainTitlebarTheme(const slint::ComponentHandle<ui::MainWindow>& main);

}  // namespace crossdesk

#endif
