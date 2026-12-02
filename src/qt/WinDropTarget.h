// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Dov Grobgeld
#pragma once

// WinDropTarget.h - Windows-only: accept dropped files on a top-level window
// with a custom OLE IDropTarget instead of Qt's, so we can tell the shell to
// show no "Copy" drop-effect label next to the cursor (Qt's own target gives
// no access to the incoming IDataObject, which is where that is set).

#include <QStringList>
#include <QWidget>

#include <functional>

namespace givqt
{

// Registers a drop target on `window`'s native handle (creating it if
// needed). `onDrop` runs later from the event loop, not inside OLE's modal
// drag loop, so it's safe to do a slow load from it. Returns false on failure.
bool installFileDropTarget(QWidget* window, std::function<void(QStringList)> onDrop);

// Same for any native window by handle (a WId, i.e. an HWND). Needed for the embedded Vulkan window and its
// container: Qt registered its own drop target on the Vulkan window while it was still a top-level, and it
// stays on the child HWND after the reparenting, where it refuses every file drag before the parent's
// target is ever asked.
bool installFileDropTarget(WId window, std::function<void(QStringList)> onDrop);

// Registers the drop target on every native child window of `window` that exists right now (the embedded Vulkan
// window and its container). Found through Win32 rather than QWidget::winId(): calling winId() on the container
// or the Vulkan window makes Qt turn them into native windows, which left the Vulkan canvas blank.
void installFileDropTargetOnChildren(QWidget* window, std::function<void(QStringList)> onDrop);

} // namespace givqt
