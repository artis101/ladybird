/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Noncopyable.h>
#include <AK/Optional.h>
#include <AK/OwnPtr.h>
#include <AK/Platform.h>
#include <AK/Types.h>
#include <LibWebCommon/Page/EventResult.h>
#include <LibWebCommon/Page/InputEvent.h>

#include <QImage>
#include <QPalette>
#include <QPointF>
#include <QPointer>
#include <QRectF>
#include <QSize>

class QNativeGestureEvent;
class QVariantAnimation;
class QWheelEvent;
class QWidget;

namespace Ladybird {

class WebContentView;

enum class SwipeNavigationDirection : i8 {
    Back = -1,
    Forward = 1,
};

// Shared indicator geometry and Retina-aware rendering used by both the macOS Core Animation layer and the Qt overlay.
QRectF swipe_navigation_indicator_rect(QSize viewport_size, SwipeNavigationDirection, qreal progress);
QImage render_swipe_navigation_indicator(SwipeNavigationDirection, qreal progress, bool ready_to_commit, qreal device_pixel_ratio, QPalette const&);

class SwipeNavigationController {
    AK_MAKE_NONCOPYABLE(SwipeNavigationController);
    AK_MAKE_NONMOVABLE(SwipeNavigationController);

public:
    AK_ALLOC_WITH_KMALLOC;
    explicit SwipeNavigationController(WebContentView&);
    ~SwipeNavigationController();

    // Handles discrete 3-finger swipes (Qt::SwipeNativeGesture on macOS) and Wayland 3-finger pans (Qt::PanNativeGesture).
    bool handle_native_gesture(QNativeGestureEvent const&);

    // Returns true if this controller consumed the wheel event (e.g., while an active swipe is in progress).
    // Otherwise returns false so WebContentView forwards the wheel event to Compositor/WebContent, optionally attaching
    // SwipeNavigationWheelData to out_browser_data for candidate horizontal swipes.
    bool intercept_wheel_event(QWheelEvent const&, QPointF wheel_delta, Web::WheelDeltaPrecision, Web::ScrollGesturePhase, OwnPtr<Web::BrowserInputData>& out_browser_data);

    void handle_finished_mouse_event(Web::MouseEvent const&, Web::EventResult);

    void update_geometry();
    void cancel();

private:
    enum class State : u8 {
        Idle,
        PendingEvaluation,
        LockedOut,
        ActiveQt,
        ActiveAppKit,
    };

    bool can_start_swipe() const;
    bool can_navigate_in_direction(SwipeNavigationDirection) const;
    void commit_navigation(SwipeNavigationDirection);
    void start_qt_swipe(SwipeNavigationDirection, qreal initial_delta);
    void update_qt_swipe_visual();
    void finish_qt_swipe(bool allow_commit);
    void show_indicator(SwipeNavigationDirection, qreal progress, bool ready_to_commit);
    void hide_indicator();
    void start_dismiss_animation(SwipeNavigationDirection, qreal from_progress, bool committed);
    void stop_dismiss_animation();

    WebContentView& m_view;
    State m_state { State::Idle };
    u64 m_gesture_serial { 0 };

    // Pending / active two-finger wheel swipe state.
    SwipeNavigationDirection m_direction { SwipeNavigationDirection::Back };
    qreal m_accumulated_delta { 0 };
    bool m_fingers_down { false };
    bool m_did_commit_current_gesture { false };

    // Wayland 3-finger PanNativeGesture state.
    bool m_tracking_native_pan { false };
    qreal m_native_pan_delta_x { 0 };
    qreal m_native_pan_delta_y { 0 };

    // Last shown indicator state for geometry updates on resize.
    Optional<SwipeNavigationDirection> m_indicator_direction;
    qreal m_indicator_progress { 0 };
    bool m_indicator_ready { false };

    QPointer<QWidget> m_overlay_widget;
    QPointer<QVariantAnimation> m_dismiss_animation;
#ifdef AK_OS_MACOS
    u64 m_active_appkit_session_id { 0 };
#endif
};

}
