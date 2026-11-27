/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <UI/Qt/SwipeNavigation.h>

#include <AK/Math.h>
#include <UI/Qt/Icon.h>
#include <UI/Qt/Theme.h>
#include <UI/Qt/WebContentView.h>

#ifdef AK_OS_MACOS
#    include <UI/Qt/SwipeNavigationMac.h>
#endif

#include <QEasingCurve>
#include <QNativeGestureEvent>
#include <QPainter>
#include <QRadialGradient>
#include <QVariantAnimation>
#include <QWheelEvent>
#include <QWidget>

namespace Ladybird {

namespace {

constexpr qreal INDICATOR_PILL_DIAMETER = 44.0;
constexpr qreal INDICATOR_SHADOW_PADDING = 12.0;
constexpr qreal INDICATOR_CANVAS_SIZE = INDICATOR_PILL_DIAMETER + INDICATOR_SHADOW_PADDING * 2.0;
constexpr qreal INDICATOR_RESTING_EDGE_INSET = 18.0;
constexpr qreal INDICATOR_MAX_OVERPULL = 12.0;

// Horizontal trackpad travel (in logical pixels) required to commit a swipe on non-AppKit platforms.
constexpr qreal QT_SWIPE_COMMIT_DISTANCE = 140.0;
// Horizontal travel required to commit a rapid flick whose fingers lifted before WebContent's async reply arrived.
constexpr qreal QUICK_FLICK_COMMIT_DISTANCE = 64.0;
// Horizontal travel for Wayland 3-finger PanNativeGesture.
constexpr qreal NATIVE_PAN_COMMIT_DISTANCE = 100.0;
// Horizontal dominance ratio so vertical or diagonal scrolls never start swipe navigation.
constexpr qreal HORIZONTAL_DOMINANCE_RATIO = 1.2;

struct SwipeNavigationWheelData final : Web::BrowserInputData {
    SwipeNavigationWheelData(u64 gesture_serial, SwipeNavigationDirection direction, u64 native_event_serial)
        : gesture_serial(gesture_serial)
        , direction(direction)
        , native_event_serial(native_event_serial)
    {
    }

    u64 gesture_serial { 0 };
    SwipeNavigationDirection direction { SwipeNavigationDirection::Back };
    u64 native_event_serial { 0 };
};

class SwipeNavigationOverlayWidget final : public QWidget {
public:
    explicit SwipeNavigationOverlayWidget(QWidget* parent)
        : QWidget(parent)
    {
        setAttribute(Qt::WA_TransparentForMouseEvents, true);
        setAttribute(Qt::WA_TranslucentBackground, true);
        setAttribute(Qt::WA_NoSystemBackground, true);
        setFocusPolicy(Qt::NoFocus);
        hide();
    }

    void update_indicator(QRectF const& rect, QImage image)
    {
        m_image = AK::move(image);
        setGeometry(rect.toAlignedRect());
        if (!isVisible())
            show();
        raise();
        update();
    }

    void clear_indicator()
    {
        m_image = {};
        if (isVisible())
            hide();
    }

protected:
    virtual void paintEvent(QPaintEvent*) override
    {
        if (m_image.isNull())
            return;
        QPainter painter(this);
        painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
        painter.drawImage(rect(), m_image);
    }

private:
    QImage m_image;
};

qreal damped_progress(qreal raw_progress)
{
    if (raw_progress <= 0.0)
        return 0.0;
    if (raw_progress <= 1.0)
        return raw_progress;
    return 1.0 + (1.0 - AK::exp(-(raw_progress - 1.0) * 1.5)) * 0.35;
}

}

QRectF swipe_navigation_indicator_rect(QSize viewport_size, SwipeNavigationDirection direction, qreal progress)
{
    qreal clamped_visual = min(max(progress, 0.0), 1.0);
    qreal overpull = progress > 1.0 ? (1.0 - AK::exp(-(progress - 1.0) * 2.0)) * INDICATOR_MAX_OVERPULL : 0.0;
    // Ease out slightly so the pill glides in smoothly from the edge.
    qreal travel = 1.0 - (1.0 - clamped_visual) * (1.0 - clamped_visual);

    qreal const hidden_x = direction == SwipeNavigationDirection::Back
        ? -INDICATOR_PILL_DIAMETER - INDICATOR_SHADOW_PADDING
        : static_cast<qreal>(viewport_size.width()) - INDICATOR_SHADOW_PADDING;
    qreal const resting_x = direction == SwipeNavigationDirection::Back
        ? INDICATOR_RESTING_EDGE_INSET - INDICATOR_SHADOW_PADDING
        : static_cast<qreal>(viewport_size.width()) - INDICATOR_RESTING_EDGE_INSET - INDICATOR_PILL_DIAMETER - INDICATOR_SHADOW_PADDING;

    qreal x = hidden_x + (resting_x - hidden_x) * travel;
    x += direction == SwipeNavigationDirection::Back ? overpull : -overpull;

    qreal const y = (static_cast<qreal>(viewport_size.height()) - INDICATOR_CANVAS_SIZE) / 2.0;
    return QRectF { x, y, INDICATOR_CANVAS_SIZE, INDICATOR_CANVAS_SIZE };
}

QImage render_swipe_navigation_indicator(SwipeNavigationDirection direction, qreal progress, bool ready_to_commit, qreal device_pixel_ratio, QPalette const& palette)
{
    qreal const dpr = max(device_pixel_ratio, 1.0);
    int const pixel_size = static_cast<int>(AK::ceil(INDICATOR_CANVAS_SIZE * dpr));
    QImage image(pixel_size, pixel_size, QImage::Format_ARGB32_Premultiplied);
    image.setDevicePixelRatio(dpr);
    image.fill(Qt::transparent);

    qreal const clamped = min(max(progress, 0.0), 1.0);
    if (clamped <= 0.001)
        return image;

    QPainter painter(&image);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setRenderHint(QPainter::SmoothPixmapTransform, true);

    qreal const opacity = min(clamped * 2.2, 1.0);
    painter.setOpacity(opacity);

    qreal const scale = ready_to_commit ? 1.08 : (0.86 + 0.14 * clamped);
    qreal const center = INDICATOR_CANVAS_SIZE / 2.0;
    painter.translate(center, center);
    painter.scale(scale, scale);

    qreal const radius = INDICATOR_PILL_DIAMETER / 2.0;

    // Soft ambient shadow beneath the pill.
    QRadialGradient shadow_gradient(0.0, 2.0, radius + 9.0);
    qreal const shadow_alpha = Theme::is_dark(palette) ? 0.38 : 0.20;
    shadow_gradient.setColorAt(0.0, QColor::fromRgbF(0.0, 0.0, 0.0, shadow_alpha));
    shadow_gradient.setColorAt(0.68, QColor::fromRgbF(0.0, 0.0, 0.0, shadow_alpha * 0.45));
    shadow_gradient.setColorAt(1.0, QColor::fromRgbF(0.0, 0.0, 0.0, 0.0));
    painter.setPen(Qt::NoPen);
    painter.setBrush(shadow_gradient);
    painter.drawEllipse(QPointF { 0.0, 2.0 }, radius + 9.0, radius + 9.0);

    // Circular pill fill and subtle outline using Ladybird's theme palette.
    auto const& panel = Theme::panel();
    QColor const fill_color = ready_to_commit ? Theme::accent_fill() : panel.surface;
    QColor const border_color = ready_to_commit ? fill_color : panel.edge;
    QColor const icon_color = ready_to_commit ? QColor(Qt::white) : panel.body;

    painter.setBrush(fill_color);
    painter.setPen(QPen(border_color, 1.0));
    painter.drawEllipse(QPointF { 0.0, 0.0 }, radius, radius);

    // Draw Ladybird's Back / Forward chrome vector icon centered in the pill.
    auto const chrome_icon = direction == SwipeNavigationDirection::Back ? ChromeIcon::Back : ChromeIcon::Forward;
    auto icon_pixmap = create_chrome_icon_pixmap(chrome_icon, icon_color, dpr);
    qreal const icon_logical_size = 18.0;
    QRectF const icon_rect { -icon_logical_size / 2.0, -icon_logical_size / 2.0, icon_logical_size, icon_logical_size };
    painter.drawPixmap(icon_rect, icon_pixmap, QRectF { QPointF { 0, 0 }, QSizeF { icon_pixmap.size() } });

    return image;
}

SwipeNavigationController::SwipeNavigationController(WebContentView& view)
    : m_view(view)
{
}

SwipeNavigationController::~SwipeNavigationController()
{
    cancel();
}

bool SwipeNavigationController::can_start_swipe() const
{
    if (!m_view.is_tab() || !m_view.isVisible())
        return false;
    if (m_view.crash_overlay_active() || m_view.is_page_covered_by_overlay() || m_view.is_node_picker_active())
        return false;
    if (m_view.has_active_popup_or_picker())
        return false;
    return m_view.can_navigate_back() || m_view.can_navigate_forward();
}

bool SwipeNavigationController::can_navigate_in_direction(SwipeNavigationDirection direction) const
{
    return direction == SwipeNavigationDirection::Back ? m_view.can_navigate_back() : m_view.can_navigate_forward();
}

void SwipeNavigationController::commit_navigation(SwipeNavigationDirection direction)
{
    if (m_did_commit_current_gesture)
        return;
    if (!can_navigate_in_direction(direction))
        return;
    m_did_commit_current_gesture = true;
    m_view.traverse_the_history_by_delta(to_underlying(direction));
}

bool SwipeNavigationController::handle_native_gesture(QNativeGestureEvent const& event)
{
    switch (event.gestureType()) {
    case Qt::SwipeNativeGesture: {
        // Discrete swipe (e.g. macOS 3-finger swipe setting): 0 deg = right (Back), 180 deg = left (Forward).
        if (!can_start_swipe() || event.modifiers() != Qt::NoModifier)
            return false;

        qreal angle = AK::fmod(event.value(), 360.0);
        if (angle < 0.0)
            angle += 360.0;

        Optional<SwipeNavigationDirection> direction;
        if (angle < 45.0 || angle > 315.0)
            direction = SwipeNavigationDirection::Back;
        else if (angle > 135.0 && angle < 225.0)
            direction = SwipeNavigationDirection::Forward;

        if (!direction.has_value() || !can_navigate_in_direction(*direction))
            return false;

        m_did_commit_current_gesture = false;
        commit_navigation(*direction);
        return true;
    }

    case Qt::BeginNativeGesture:
        m_tracking_native_pan = false;
        m_native_pan_delta_x = 0.0;
        m_native_pan_delta_y = 0.0;
        return false;

    case Qt::PanNativeGesture: {
        // Wayland delivers 3+ finger trackpad swipes as Qt::PanNativeGesture.
        if (event.fingerCount() < 3 || event.modifiers() != Qt::NoModifier)
            return false;
        if (!m_tracking_native_pan) {
            if (!can_start_swipe())
                return false;
            m_tracking_native_pan = true;
            m_native_pan_delta_x = 0.0;
            m_native_pan_delta_y = 0.0;
            m_did_commit_current_gesture = false;
            stop_dismiss_animation();
        }

        m_native_pan_delta_x += event.delta().x();
        m_native_pan_delta_y += event.delta().y();

        if (AK::fabs(m_native_pan_delta_x) > AK::fabs(m_native_pan_delta_y) * HORIZONTAL_DOMINANCE_RATIO && AK::fabs(m_native_pan_delta_x) > 4.0) {
            auto direction = m_native_pan_delta_x > 0.0 ? SwipeNavigationDirection::Back : SwipeNavigationDirection::Forward;
            if (can_navigate_in_direction(direction)) {
                qreal const raw_progress = AK::fabs(m_native_pan_delta_x) / NATIVE_PAN_COMMIT_DISTANCE;
                show_indicator(direction, damped_progress(raw_progress), raw_progress >= 1.0);
            } else {
                hide_indicator();
            }
        }
        return true;
    }

    case Qt::EndNativeGesture: {
        if (!m_tracking_native_pan)
            return false;
        m_tracking_native_pan = false;

        bool const horizontally_dominant = AK::fabs(m_native_pan_delta_x) > AK::fabs(m_native_pan_delta_y) * HORIZONTAL_DOMINANCE_RATIO;
        auto const direction = m_native_pan_delta_x > 0.0 ? SwipeNavigationDirection::Back : SwipeNavigationDirection::Forward;
        qreal const raw_progress = AK::fabs(m_native_pan_delta_x) / NATIVE_PAN_COMMIT_DISTANCE;
        bool const should_commit = horizontally_dominant && raw_progress >= 1.0 && can_navigate_in_direction(direction);

        if (should_commit)
            commit_navigation(direction);

        if (m_indicator_direction.has_value())
            start_dismiss_animation(*m_indicator_direction, m_indicator_progress, should_commit);
        else
            hide_indicator();

        m_native_pan_delta_x = 0.0;
        m_native_pan_delta_y = 0.0;
        return true;
    }

    default:
        return false;
    }
}

bool SwipeNavigationController::intercept_wheel_event(
    QWheelEvent const& event,
    QPointF wheel_delta,
    Web::WheelDeltaPrecision precision,
    Web::ScrollGesturePhase phase,
    OwnPtr<Web::BrowserInputData>& out_browser_data)
{
    if (m_state == State::ActiveAppKit) {
        // AppKit's trackSwipeEventWithOptions: owns this gesture; do not forward duplicate wheel events to WebContent.
        return true;
    }

    if (m_state == State::ActiveQt) {
        if (phase == Web::ScrollGesturePhase::Ongoing) {
            // wheel_delta.x() is negative when swiping right (Back) and positive when swiping left (Forward).
            m_accumulated_delta += -wheel_delta.x();
            update_qt_swipe_visual();
            return true;
        }
        if (phase == Web::ScrollGesturePhase::Ended || phase == Web::ScrollGesturePhase::Momentum) {
            finish_qt_swipe(true);
            if (phase == Web::ScrollGesturePhase::Momentum)
                m_state = State::LockedOut;
            return true;
        }
        return true;
    }

    if (m_state == State::LockedOut) {
        if (phase == Web::ScrollGesturePhase::Ended || phase == Web::ScrollGesturePhase::None)
            m_state = State::Idle;
        return false;
    }

    if (m_state == State::PendingEvaluation) {
        if (phase == Web::ScrollGesturePhase::Ended || phase == Web::ScrollGesturePhase::Momentum) {
            m_fingers_down = false;
            return false;
        }
        if (phase == Web::ScrollGesturePhase::Ongoing) {
            m_accumulated_delta += -wheel_delta.x();
            u64 native_event_serial = 0;
#ifdef AK_OS_MACOS
            native_event_serial = latest_appkit_scroll_event_serial_for_swipe(event);
#else
            (void)event;
#endif
            out_browser_data = make<SwipeNavigationWheelData>(m_gesture_serial, m_direction, native_event_serial);
        }
        return false;
    }

    // State::Idle — evaluate whether a brand new continuous trackpad gesture qualifies as a horizontal swipe candidate.
    if (phase != Web::ScrollGesturePhase::Ongoing)
        return false;

    if (wheel_delta.isNull())
        return false;

    if (precision != Web::WheelDeltaPrecision::Precise || event.modifiers() != Qt::NoModifier || !can_start_swipe()) {
        m_state = State::LockedOut;
        return false;
    }

#ifdef AK_OS_MACOS
    if (!appkit_swipe_tracking_from_scroll_events_enabled()) {
        m_state = State::LockedOut;
        return false;
    }
#endif

    bool const horizontally_dominant = AK::fabs(wheel_delta.x()) > AK::fabs(wheel_delta.y()) * HORIZONTAL_DOMINANCE_RATIO;
    if (!horizontally_dominant) {
        m_state = State::LockedOut;
        return false;
    }

    // wheel_delta.x() < 0 pulls content right (past left edge -> Back); wheel_delta.x() > 0 pulls left (-> Forward).
    auto const direction = wheel_delta.x() < 0.0 ? SwipeNavigationDirection::Back : SwipeNavigationDirection::Forward;
    if (!can_navigate_in_direction(direction)) {
        m_state = State::LockedOut;
        return false;
    }

    u64 native_event_serial = 0;
#ifdef AK_OS_MACOS
    native_event_serial = latest_appkit_scroll_event_serial_for_swipe(event);
#endif

    m_gesture_serial++;
    m_state = State::PendingEvaluation;
    m_direction = direction;
    m_accumulated_delta = -wheel_delta.x();
    m_fingers_down = true;
    m_did_commit_current_gesture = false;
    out_browser_data = make<SwipeNavigationWheelData>(m_gesture_serial, direction, native_event_serial);
    return false;
}

void SwipeNavigationController::handle_finished_mouse_event(Web::MouseEvent const& event, Web::EventResult result)
{
    if (event.type != Web::MouseEvent::Type::MouseWheel || !event.browser_data)
        return;

    auto const* swipe_data = static_cast<SwipeNavigationWheelData const*>(event.browser_data.ptr());
    if (!swipe_data || swipe_data->gesture_serial != m_gesture_serial)
        return;

    if (m_state != State::PendingEvaluation)
        return;

    // Coalesced wheel events report Dropped while the merged event carrying the same gesture_serial reports the real result.
    if (result == Web::EventResult::Dropped)
        return;

    if (result != Web::EventResult::Accepted) {
        m_state = m_fingers_down ? State::LockedOut : State::Idle;
        return;
    }

    if (!can_start_swipe() || !can_navigate_in_direction(swipe_data->direction)) {
        m_state = m_fingers_down ? State::LockedOut : State::Idle;
        return;
    }

    // Release any initial compositor scroll latch or 1-frame elastic stretch before swipe tracking takes over.
    m_view.send_synthetic_wheel_gesture_end();

#ifdef AK_OS_MACOS
    if (m_fingers_down && swipe_data->native_event_serial != 0) {
        stop_dismiss_animation();
        m_state = State::ActiveAppKit;
        m_did_commit_current_gesture = false;

        auto const session_id = m_gesture_serial;
        m_active_appkit_session_id = session_id;
        QPointer<WebContentView> weak_view = &m_view;

        AppKitSwipeCallbacks callbacks {
            .on_progress = [this, weak_view, session_id](SwipeNavigationDirection direction, qreal progress, bool ready_to_commit) {
                if (!weak_view || m_state != State::ActiveAppKit || m_active_appkit_session_id != session_id)
                    return;
                show_indicator(direction, progress, ready_to_commit); },
            .on_commit = [this, weak_view, session_id](SwipeNavigationDirection direction) {
                if (!weak_view || m_state != State::ActiveAppKit || m_active_appkit_session_id != session_id)
                    return;
                commit_navigation(direction); },
            .on_complete = [this, weak_view, session_id]() {
                if (!weak_view || m_active_appkit_session_id != session_id)
                    return;
                m_active_appkit_session_id = 0;
                hide_indicator();
                if (m_state == State::ActiveAppKit)
                    m_state = State::Idle; },
        };

        if (start_appkit_history_swipe(m_view, swipe_data->native_event_serial, m_view.can_navigate_back(), m_view.can_navigate_forward(), AK::move(callbacks)))
            return;

        m_active_appkit_session_id = 0;
        m_state = State::Idle;
    }

    if (!m_fingers_down) {
        qreal const signed_delta = swipe_data->direction == SwipeNavigationDirection::Back ? m_accumulated_delta : -m_accumulated_delta;
        if (signed_delta >= QUICK_FLICK_COMMIT_DISTANCE)
            commit_navigation(swipe_data->direction);
        m_state = State::Idle;
        return;
    }

    // Fallback to Qt-driven tracking if AppKit could not attach to the scroll event.
    start_qt_swipe(swipe_data->direction, m_accumulated_delta);
#else
    if (!m_fingers_down) {
        qreal const signed_delta = swipe_data->direction == SwipeNavigationDirection::Back ? m_accumulated_delta : -m_accumulated_delta;
        if (signed_delta >= QUICK_FLICK_COMMIT_DISTANCE)
            commit_navigation(swipe_data->direction);
        m_state = State::Idle;
        return;
    }

    start_qt_swipe(swipe_data->direction, m_accumulated_delta);
#endif
}

void SwipeNavigationController::start_qt_swipe(SwipeNavigationDirection direction, qreal initial_delta)
{
    stop_dismiss_animation();
    m_state = State::ActiveQt;
    m_direction = direction;
    m_accumulated_delta = initial_delta;
    m_did_commit_current_gesture = false;
    update_qt_swipe_visual();
}

void SwipeNavigationController::update_qt_swipe_visual()
{
    qreal const directional_delta = m_direction == SwipeNavigationDirection::Back ? m_accumulated_delta : -m_accumulated_delta;
    if (directional_delta <= 0.0) {
        hide_indicator();
        return;
    }
    qreal const raw_progress = directional_delta / QT_SWIPE_COMMIT_DISTANCE;
    show_indicator(m_direction, damped_progress(raw_progress), raw_progress >= 1.0);
}

void SwipeNavigationController::finish_qt_swipe(bool allow_commit)
{
    qreal const directional_delta = m_direction == SwipeNavigationDirection::Back ? m_accumulated_delta : -m_accumulated_delta;
    qreal const raw_progress = max(directional_delta, 0.0) / QT_SWIPE_COMMIT_DISTANCE;
    bool const should_commit = allow_commit && raw_progress >= 1.0 && can_navigate_in_direction(m_direction);

    if (should_commit)
        commit_navigation(m_direction);

    if (m_indicator_direction.has_value())
        start_dismiss_animation(*m_indicator_direction, m_indicator_progress, should_commit);
    else
        hide_indicator();

    m_state = State::Idle;
    m_accumulated_delta = 0.0;
    m_fingers_down = false;
}

void SwipeNavigationController::show_indicator(SwipeNavigationDirection direction, qreal progress, bool ready_to_commit)
{
    m_indicator_direction = direction;
    m_indicator_progress = progress;
    m_indicator_ready = ready_to_commit;

    auto const rect = swipe_navigation_indicator_rect(m_view.size(), direction, progress);
    auto image = render_swipe_navigation_indicator(direction, progress, ready_to_commit, m_view.device_pixel_ratio(), m_view.palette());

#ifdef AK_OS_MACOS
    update_appkit_swipe_indicator_layer(m_view, rect, image);
#else
    if (!m_overlay_widget) {
        m_overlay_widget = new SwipeNavigationOverlayWidget(&m_view);
        m_view.add_floating_surface(*m_overlay_widget);
    }
    static_cast<SwipeNavigationOverlayWidget*>(m_overlay_widget.data())->update_indicator(rect, AK::move(image));
#endif
}

void SwipeNavigationController::hide_indicator()
{
    m_indicator_direction = {};
    m_indicator_progress = 0.0;
    m_indicator_ready = false;

#ifdef AK_OS_MACOS
    hide_appkit_swipe_indicator_layer(m_view);
#else
    if (m_overlay_widget)
        static_cast<SwipeNavigationOverlayWidget*>(m_overlay_widget.data())->clear_indicator();
#endif
}

void SwipeNavigationController::start_dismiss_animation(SwipeNavigationDirection direction, qreal from_progress, bool committed)
{
    stop_dismiss_animation();
    if (from_progress <= 0.01) {
        hide_indicator();
        return;
    }

    auto* animation = new QVariantAnimation(&m_view);
    animation->setDuration(committed ? 160 : 180);
    animation->setStartValue(from_progress);
    animation->setEndValue(0.0);
    animation->setEasingCurve(QEasingCurve::OutCubic);
    QPointer<WebContentView> weak_view = &m_view;
    QObject::connect(animation, &QVariantAnimation::valueChanged, &m_view, [this, weak_view, direction, committed](QVariant const& value) {
        if (!weak_view)
            return;
        show_indicator(direction, value.toReal(), committed);
    });
    QObject::connect(animation, &QVariantAnimation::finished, &m_view, [this, weak_view, animation]() {
        if (weak_view) {
            if (m_dismiss_animation == animation)
                m_dismiss_animation = nullptr;
            hide_indicator();
        }
        animation->deleteLater();
    });
    m_dismiss_animation = animation;
    animation->start();
}

void SwipeNavigationController::stop_dismiss_animation()
{
    if (!m_dismiss_animation)
        return;
    auto* animation = m_dismiss_animation.data();
    m_dismiss_animation = nullptr;
    animation->stop();
    animation->deleteLater();
}

void SwipeNavigationController::update_geometry()
{
    if (!m_indicator_direction.has_value())
        return;
    show_indicator(*m_indicator_direction, m_indicator_progress, m_indicator_ready);
}

void SwipeNavigationController::cancel()
{
    stop_dismiss_animation();
#ifdef AK_OS_MACOS
    if (m_active_appkit_session_id != 0) {
        cancel_appkit_history_swipe(m_view);
        m_active_appkit_session_id = 0;
    }
#endif
    hide_indicator();
#ifndef AK_OS_MACOS
    if (m_overlay_widget) {
        m_view.remove_floating_surface(*m_overlay_widget);
        delete m_overlay_widget.data();
        m_overlay_widget = nullptr;
    }
#endif
    m_tracking_native_pan = false;
    m_native_pan_delta_x = 0.0;
    m_native_pan_delta_y = 0.0;
    m_accumulated_delta = 0.0;
    m_fingers_down = false;
    m_did_commit_current_gesture = false;
    m_state = State::Idle;
}

}
