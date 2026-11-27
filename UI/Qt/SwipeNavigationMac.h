/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Function.h>
#include <AK/Platform.h>
#include <AK/Types.h>
#include <UI/Qt/SwipeNavigation.h>

#include <QImage>
#include <QRectF>

class QWheelEvent;
class QWidget;

namespace Ladybird {

#if defined(AK_OS_MACOS)

struct AppKitSwipeCallbacks {
    Function<void(SwipeNavigationDirection, qreal progress, bool ready_to_commit)> on_progress;
    Function<void(SwipeNavigationDirection)> on_commit;
    Function<void()> on_complete;
};

// Called from MacWindow.mm's native event filter for every NSEvent.
void record_appkit_scroll_event_for_swipe(void* ns_event);

// Returns whether macOS "Swipe between pages" with scroll gestures is enabled in System Settings.
bool appkit_swipe_tracking_from_scroll_events_enabled();

// Returns the serial of the recorded NSEvent matching the given QWheelEvent, or 0 if unavailable.
u64 latest_appkit_scroll_event_serial_for_swipe(QWheelEvent const&);

// Starts AppKit's native fluid swipe tracking on the recorded scroll event.
bool start_appkit_history_swipe(QWidget& view, u64 native_event_serial, bool can_go_back, bool can_go_forward, AppKitSwipeCallbacks);

// Cancels any active AppKit history swipe session and removes the indicator layer for the given view.
void cancel_appkit_history_swipe(QWidget& view);

// Updates or hides the Core Animation indicator layer stacked above WebContentView's IOSurface layer.
void update_appkit_swipe_indicator_layer(QWidget& view, QRectF const& rect, QImage const& image);
void hide_appkit_swipe_indicator_layer(QWidget& view);

#endif

}
