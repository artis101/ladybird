/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <UI/Qt/SwipeNavigationMac.h>

#include <AK/HashMap.h>
#include <AK/Math.h>
#include <AK/OwnPtr.h>
#include <AK/RefCounted.h>
#include <AK/RefPtr.h>
#include <UI/Qt/MacWindow.h>

#include <QPointer>
#include <QWheelEvent>
#include <QWidget>

#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>

@interface LadybirdRecordedSwipeScrollEvent : NSObject
@property (nonatomic, assign) u64 serial;
@property (nonatomic, assign) u64 timestampInMilliseconds;
@property (nonatomic, strong) NSEvent* event;
@end

@implementation LadybirdRecordedSwipeScrollEvent
@end

namespace Ladybird {

namespace {

// AppKit commits trackSwipeEventWithOptions: around ~0.3-0.35 of a page; scaling the pill progress to this threshold
// makes the pill highlight right when lifting fingers will navigate.
constexpr CGFloat APPKIT_SWIPE_READY_THRESHOLD = 0.35;
constexpr NSUInteger MAX_RECORDED_SWIPE_SCROLL_EVENTS = 12;

NSMutableArray<LadybirdRecordedSwipeScrollEvent*>* recorded_scroll_events()
{
    static NSMutableArray<LadybirdRecordedSwipeScrollEvent*>* events = [NSMutableArray array];
    return events;
}

u64 s_next_scroll_event_serial = 1;

struct SharedAppKitSwipeSession final : RefCounted<SharedAppKitSwipeSession> {
    explicit SharedAppKitSwipeSession(AppKitSwipeCallbacks callbacks)
        : callbacks(AK::move(callbacks))
    {
    }

    AppKitSwipeCallbacks callbacks;
    bool cancelled { false };
};

struct ActiveAppKitSwipeState {
    AK_ALLOC_WITH_KMALLOC;
    RefPtr<SharedAppKitSwipeSession> active_session;
    CALayer* __strong indicator_layer { nil };
};

HashMap<QWidget*, OwnPtr<ActiveAppKitSwipeState>> s_view_swipe_states;

ActiveAppKitSwipeState& ensure_swipe_state(QWidget& view)
{
    return *s_view_swipe_states.ensure(&view, [] {
        return make<ActiveAppKitSwipeState>();
    });
}

NSEvent* take_recorded_event_by_serial(u64 serial)
{
    auto* events = recorded_scroll_events();
    for (NSInteger index = static_cast<NSInteger>(events.count) - 1; index >= 0; --index) {
        LadybirdRecordedSwipeScrollEvent* entry = events[static_cast<NSUInteger>(index)];
        if (entry.serial == serial)
            return entry.event;
    }
    return nil;
}

}

void record_appkit_scroll_event_for_swipe(void* raw_ns_event)
{
    NSEvent* event = (__bridge NSEvent*)raw_ns_event;
    if (!event || event.type != NSEventTypeScrollWheel)
        return;

    // Only track physical touch-gesture scroll events (never momentum or legacy discrete wheel events).
    if (event.phase == NSEventPhaseNone || event.momentumPhase != NSEventPhaseNone)
        return;

    if (event.phase == NSEventPhaseEnded || event.phase == NSEventPhaseCancelled) {
        [recorded_scroll_events() removeAllObjects];
        return;
    }

    auto* entry = [[LadybirdRecordedSwipeScrollEvent alloc] init];
    entry.serial = s_next_scroll_event_serial++;
    entry.timestampInMilliseconds = static_cast<u64>(event.timestamp * 1000.0);
    entry.event = event;

    auto* events = recorded_scroll_events();
    if (events.count >= MAX_RECORDED_SWIPE_SCROLL_EVENTS)
        [events removeObjectAtIndex:0];
    [events addObject:entry];
}

bool appkit_swipe_tracking_from_scroll_events_enabled()
{
    return [NSEvent isSwipeTrackingFromScrollEventsEnabled];
}

u64 latest_appkit_scroll_event_serial_for_swipe(QWheelEvent const& wheel_event)
{
    auto* events = recorded_scroll_events();
    if (events.count == 0)
        return 0;

    u64 const target_timestamp = static_cast<u64>(wheel_event.timestamp());
    for (NSInteger index = static_cast<NSInteger>(events.count) - 1; index >= 0; --index) {
        LadybirdRecordedSwipeScrollEvent* entry = events[static_cast<NSUInteger>(index)];
        if (entry.timestampInMilliseconds == target_timestamp)
            return entry.serial;
    }

    // Fall back to the most recent active gesture scroll event if timestamps drifted by 1ms.
    return events.lastObject.serial;
}

bool start_appkit_history_swipe(
    QWidget& view,
    u64 native_event_serial,
    bool can_go_back,
    bool can_go_forward,
    AppKitSwipeCallbacks callbacks)
{
    if (!appkit_swipe_tracking_from_scroll_events_enabled())
        return false;

    NSEvent* scroll_event = take_recorded_event_by_serial(native_event_serial);
    if (!scroll_event)
        return false;

    // Per AppKit's trackSwipeEventWithOptions: convention:
    //   minDampenThreshold <= 0 corresponds to Forward (-1.0 when forward history exists)
    //   maxDampenThreshold >= 0 corresponds to Back (+1.0 when back history exists)
    CGFloat const min_threshold = can_go_forward ? -1.0 : 0.0;
    CGFloat const max_threshold = can_go_back ? 1.0 : 0.0;
    if (min_threshold == 0.0 && max_threshold == 0.0)
        return false;

    auto& state = ensure_swipe_state(view);
    if (state.active_session)
        state.active_session->cancelled = true;
    auto session = make_ref_counted<SharedAppKitSwipeSession>(AK::move(callbacks));
    state.active_session = session;

    QPointer<QWidget> weak_view = &view;
    __block bool did_commit = false;

    [scroll_event trackSwipeEventWithOptions:(NSEventSwipeTrackingLockDirection | NSEventSwipeTrackingClampGestureAmount)
                    dampenAmountThresholdMin:min_threshold
                                         max:max_threshold
                                usingHandler:^(CGFloat gesture_amount, NSEventPhase phase, BOOL is_complete, BOOL* stop) {
                                    if (!weak_view || session->cancelled) {
                                        *stop = YES;
                                        return;
                                    }

                                    if (gesture_amount != 0.0) {
                                        auto const direction = gesture_amount > 0.0 ? SwipeNavigationDirection::Back : SwipeNavigationDirection::Forward;
                                        bool const direction_allowed = direction == SwipeNavigationDirection::Back ? can_go_back : can_go_forward;
                                        if (direction_allowed && session->callbacks.on_progress) {
                                            CGFloat const abs_amount = AK::fabs(gesture_amount);
                                            CGFloat const visual_progress = abs_amount / APPKIT_SWIPE_READY_THRESHOLD;
                                            bool const ready = abs_amount >= APPKIT_SWIPE_READY_THRESHOLD || did_commit;
                                            session->callbacks.on_progress(direction, static_cast<qreal>(visual_progress), ready);
                                        }
                                    }

                                    // Per Apple documentation, NSEventPhaseEnded fires when the user physically finished
                                    // a successful swipe (unsuccessful swipes end with NSEventPhaseCancelled/MayBegin).
                                    if (phase == NSEventPhaseEnded && !did_commit) {
                                        if (gesture_amount > 0.0 && can_go_back) {
                                            did_commit = true;
                                            if (session->callbacks.on_commit)
                                                session->callbacks.on_commit(SwipeNavigationDirection::Back);
                                        } else if (gesture_amount < 0.0 && can_go_forward) {
                                            did_commit = true;
                                            if (session->callbacks.on_commit)
                                                session->callbacks.on_commit(SwipeNavigationDirection::Forward);
                                        }
                                    }

                                    if (is_complete) {
                                        if (!did_commit) {
                                            if (gesture_amount >= 0.99 && can_go_back) {
                                                did_commit = true;
                                                if (session->callbacks.on_commit)
                                                    session->callbacks.on_commit(SwipeNavigationDirection::Back);
                                            } else if (gesture_amount <= -0.99 && can_go_forward) {
                                                did_commit = true;
                                                if (session->callbacks.on_commit)
                                                    session->callbacks.on_commit(SwipeNavigationDirection::Forward);
                                            }
                                        }
                                        if (auto it = s_view_swipe_states.find(weak_view.data()); it != s_view_swipe_states.end() && it->value->active_session == session)
                                            it->value->active_session = nullptr;
                                        if (session->callbacks.on_complete)
                                            session->callbacks.on_complete();
                                    }
                                }];

    return true;
}

void cancel_appkit_history_swipe(QWidget& view)
{
    if (auto it = s_view_swipe_states.find(&view); it != s_view_swipe_states.end()) {
        if (it->value->active_session)
            it->value->active_session->cancelled = true;
        if (it->value->indicator_layer) {
            [it->value->indicator_layer removeFromSuperlayer];
            it->value->indicator_layer = nil;
        }
        s_view_swipe_states.remove(it);
    }
}

void update_appkit_swipe_indicator_layer(QWidget& view, QRectF const& rect, QImage const& image)
{
    void* raw_content_layer = appkit_content_layer(view);
    if (!raw_content_layer)
        return;

    CALayer* content_layer = (__bridge CALayer*)raw_content_layer;
    auto& state = ensure_swipe_state(view);
    if (!state.indicator_layer) {
        CALayer* layer = [[CALayer alloc] init];
        layer.actions = @ {
            @"bounds" : NSNull.null,
            @"position" : NSNull.null,
            @"contents" : NSNull.null,
            @"opacity" : NSNull.null,
            @"hidden" : NSNull.null,
            @"transform" : NSNull.null,
        };
        layer.zPosition = 1000.0;
        state.indicator_layer = layer;
    }

    CALayer* layer = state.indicator_layer;
    if (layer.superlayer != content_layer) {
        [layer removeFromSuperlayer];
        [content_layer addSublayer:layer];
    }

    if (CGImageRef cg_image = image.toCGImage()) {
        layer.contents = (__bridge id)cg_image;
        CGImageRelease(cg_image);
    } else {
        layer.contents = nil;
    }
    layer.contentsScale = image.devicePixelRatio();
    layer.frame = CGRectMake(rect.x(), rect.y(), rect.width(), rect.height());
    layer.hidden = NO;

    if (auto win_id = view.internalWinId())
        ((__bridge NSView*)reinterpret_cast<void*>(win_id)).window.viewsNeedDisplay = YES;
}

void hide_appkit_swipe_indicator_layer(QWidget& view)
{
    auto it = s_view_swipe_states.find(&view);
    if (it == s_view_swipe_states.end() || !it->value->indicator_layer)
        return;

    [it->value->indicator_layer removeFromSuperlayer];
    it->value->indicator_layer = nil;

    if (auto win_id = view.internalWinId())
        ((__bridge NSView*)reinterpret_cast<void*>(win_id)).window.viewsNeedDisplay = YES;
}

}
