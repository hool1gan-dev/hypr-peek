#include "peek.hpp"

#include "settings.hpp"
#include "slots.hpp"

#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/config/shared/animation/AnimationTree.hpp>
#include <hyprland/src/debug/log/Logger.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/state/ViewState.hpp>
#include <hyprland/src/desktop/state/WindowState.hpp>
#include <hyprland/src/desktop/view/Group.hpp>
#include <hyprland/src/desktop/view/LayerSurface.hpp>
#include <hyprland/src/desktop/view/View.hpp>
#include <hyprland/src/desktop/view/WLSurface.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/desktop/view/window/WindowGroupMembership.hpp>
#include <hyprland/src/desktop/view/window/WindowPresentation.hpp>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/helpers/time/Time.hpp>
#include <hyprland/src/layout/space/Space.hpp>
#include <hyprland/src/managers/eventLoop/EventLoopManager.hpp>
#include <hyprland/src/managers/eventLoop/EventLoopTimer.hpp>
#include <hyprland/src/managers/input/InputManager.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/plugins/PluginAPI.hpp>
#include <hyprland/src/state/MonitorState.hpp>
#include <hyprland/src/workspace/HLWorkspace.hpp>

#include <linux/input-event-codes.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <optional>
#include <string>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace peek {
    namespace {
        constexpr double EPS = 0.51;
        constexpr auto   CLOSE_TIMEOUT   = std::chrono::seconds(5);

        constexpr std::size_t LAYER_BOTTOM     = 1;
        constexpr std::size_t LAYER_TOP        = 2;
        constexpr std::size_t LAYER_OVERLAY    = 3;
        constexpr std::size_t LAYER_BACKGROUND = 0;

        using PFN_WINDOWAT  = PHLWINDOW (*)(const Desktop::CViewHitTester*, const Vector2D&, uint16_t, PHLWINDOW);
        using PFN_FAST_HIT  = bool (*)(void*, const Vector2D&, uint16_t, PHLWINDOW, PHLWINDOW&);
        using PFN_FILTER_HIT = PHLWINDOW (*)(void*, PHLWINDOW, const Vector2D&, uint16_t, PHLWINDOW);

        PFN_WINDOWAT   g_origWindowAt = nullptr;
        PFN_FAST_HIT   g_fastHit      = nullptr;
        PFN_FILTER_HIT g_filterHit    = nullptr;
        void*          g_implInstance = nullptr;

        PHLWINDOW hkWindowAt(const Desktop::CViewHitTester* self, const Vector2D& pos, uint16_t properties, PHLWINDOW ignore) {
            if (!g_origWindowAt)
                return nullptr;

            // The fast path answers hits on a peeking monitor from cached boxes and returns
            // nullptr for empty desktop. It avoids the compositor's full decoration-aware
            // hit test for the overwhelmingly common case.
            if (g_fastHit && g_implInstance) {
                PHLWINDOW fastResult = nullptr;
                if (g_fastHit(g_implInstance, pos, properties, ignore, fastResult))
                    return fastResult;
            }

            auto ORIGINAL = g_origWindowAt(self, pos, properties, ignore);
            if (!g_filterHit || !g_implInstance)
                return ORIGINAL;

            return g_filterHit(g_implInstance, ORIGINAL, pos, properties, ignore);
        }
    }

    struct CPeek::SImpl {
        enum class EPhase : uint8_t {
            Closed,
            Open,
            Closing,
        };

        struct SWindowRecord {
            PHLWINDOWREF window;
            Vector2D     originalPos;  // actual goal before Peek (must restore exactly)
            Vector2D     layoutBoxPos; // layout target before Peek (change detection)
            Vector2D     peekPos;
            Vector2D     closePos;
            CBox         hitBox;
            std::size_t  slot = 0;
        };

        struct SSession {
            PHLMONITORREF              monitor;
            std::vector<SWindowRecord> windows;
        };

        struct {
            CHyprSignalListener mouse;
            CHyprSignalListener key;

            CHyprSignalListener windowOpen;
            CHyprSignalListener windowClose;
            CHyprSignalListener windowDestroy;
            CHyprSignalListener windowFullscreen;
            CHyprSignalListener windowPin;
            CHyprSignalListener windowFloating;
            CHyprSignalListener windowMoveToWorkspace;

            CHyprSignalListener workspaceActive;
            CHyprSignalListener workspaceSpecialActive;
            CHyprSignalListener workspaceMoveToMonitor;

            CHyprSignalListener monitorAdded;
            CHyprSignalListener monitorRemoved;
            CHyprSignalListener monitorLayoutChanged;
        } m_openListeners;

        struct {
            CHyprSignalListener configPreReload;
            CHyprSignalListener swipeBegin;
            CHyprSignalListener swipeUpdate;
            CHyprSignalListener swipeEnd;
            CHyprSignalListener pinchBegin;
            CHyprSignalListener pinchUpdate;
            CHyprSignalListener pinchEnd;
        } m_globalListeners;

        struct SGestureFilterState {
            bool                    active         = false;
            bool                    beginForwarded = false;
            bool                    allow          = false;
            bool                    needsDirection = false;
            bool                    blocked        = false;
            bool                    exempt         = false;
            int                     fingers        = 0;
            Vector2D                totalDelta;
            std::vector<GestureSpec> specs;
        };

        SGestureFilterState m_swipeFilter;
        SGestureFilterState m_pinchFilter;

        UP<SEventLoopDoLaterLock> m_cleanupLock;
        SP<CEventLoopTimer> m_watchTimer;
        void*               m_handle = nullptr;
        CFunctionHook*      m_windowAtHook = nullptr;

        EPhase                         m_phase = EPhase::Closed;
        std::vector<SSession>          m_sessions;
        std::vector<PHLWINDOWREF>      m_zOrder;
        std::unordered_set<Desktop::View::CWindow*> m_peekSet;
        std::unordered_map<Desktop::View::CWindow*, SWindowRecord*> m_recordMap;
        std::unordered_set<MONITORID>  m_peekMonitors;
        std::vector<SWindowRecord*>    m_hitOrder;
        bool                           m_hitOrderDirty = false;
        uint64_t                       m_reassertCount = 0;
        PHLWINDOWREF                   m_previousFocus;
        PHLWINDOWREF                   m_pendingFocus;
        bool                           m_restoreFocusOnFinalize = false;
        bool                           m_closeAnimate           = true;
        bool                           m_pointerSynced          = false;
        std::string                    m_lastCloseReason        = "none";
        std::chrono::steady_clock::time_point m_closeStarted{};

        ~SImpl() {
            try {
                shutdown();
            } catch (...) {
                // Destructors must not escape into Hyprland's unload path.
            }
        }

        bool init(void* handle) {
            m_handle = handle;

            auto matches = HyprlandAPI::findFunctionsByName(handle, "windowAt");
            void* windowAtAddr = nullptr;
            for (const auto& match : matches) {
                if (match.demangled.contains("CViewHitTester::windowAt(")) {
                    windowAtAddr = match.address;
                    break;
                }
            }

            if (!windowAtAddr) {
                HyprlandAPI::addNotification(handle, "[peek] could not find CViewHitTester::windowAt to hook; input routing would be wrong", CHyprColor(1.0, 0.2, 0.2, 1.0),
                                             9000.0);
                return false;
            }

            m_windowAtHook = HyprlandAPI::createFunctionHook(handle, windowAtAddr, reinterpret_cast<void*>(&hkWindowAt));
            if (!m_windowAtHook || !m_windowAtHook->hook()) {
                HyprlandAPI::addNotification(handle, "[peek] failed to hook CViewHitTester::windowAt; input routing would be wrong", CHyprColor(1.0, 0.2, 0.2, 1.0),
                                             9000.0);
                if (m_windowAtHook) {
                    HyprlandAPI::removeFunctionHook(handle, m_windowAtHook);
                    m_windowAtHook = nullptr;
                }
                return false;
            }

            g_origWindowAt = reinterpret_cast<PFN_WINDOWAT>(m_windowAtHook->m_original);
            g_implInstance = this;
            g_filterHit    = [](void* self, PHLWINDOW original, const Vector2D& pos, uint16_t properties, PHLWINDOW ignore) -> PHLWINDOW {
                return static_cast<SImpl*>(self)->filterWindowAt(original, pos, properties, ignore);
            };

            m_globalListeners.configPreReload = Event::bus()->m_events.config.preReload.listen([this] {
                clearOverrides();
                onConfigPreReload();
            });

            auto& bus = Event::bus()->m_events;
            m_globalListeners.swipeBegin = bus.gesture.swipe.begin.listen([this](const IPointer::SSwipeBeginEvent& e, Event::SCallbackInfo& info) { onSwipeBegin(e, info); });
            m_globalListeners.swipeUpdate = bus.gesture.swipe.update.listen([this](const IPointer::SSwipeUpdateEvent& e, Event::SCallbackInfo& info) { onSwipeUpdate(e, info); });
            m_globalListeners.swipeEnd = bus.gesture.swipe.end.listen([this](const IPointer::SSwipeEndEvent& e, Event::SCallbackInfo& info) { onSwipeEnd(e, info); });
            m_globalListeners.pinchBegin = bus.gesture.pinch.begin.listen([this](const IPointer::SPinchBeginEvent& e, Event::SCallbackInfo& info) { onPinchBegin(e, info); });
            m_globalListeners.pinchUpdate = bus.gesture.pinch.update.listen([this](const IPointer::SPinchUpdateEvent& e, Event::SCallbackInfo& info) { onPinchUpdate(e, info); });
            m_globalListeners.pinchEnd = bus.gesture.pinch.end.listen([this](const IPointer::SPinchEndEvent& e, Event::SCallbackInfo& info) { onPinchEnd(e, info); });

            m_watchTimer = makeShared<CEventLoopTimer>(
                std::nullopt, [](SP<CEventLoopTimer> self, void* data) { static_cast<SImpl*>(data)->onWatchTimer(); }, this);
            if (g_pEventLoopManager)
                g_pEventLoopManager->addTimer(m_watchTimer);

            const auto s = getSettings();
            LOG(Log::INFO, "[peek] initialized: reveal={} animate={} respect_reserved={} all_monitors={} empty_click={} desktop_namespace={}", s.revealPx, s.animate,
                s.respectReserved, s.allMonitors, s.emptyClick, s.desktopNamespace);
            return true;
        }

        void shutdown() {
            if (m_cleanupLock)
                m_cleanupLock.reset();

            if (m_phase != EPhase::Closed) {
                m_lastCloseReason = "plugin unload";
                warpAllToRestore();
                m_restoreFocusOnFinalize = false;
                m_pendingFocus.reset();
                finalize(false);
            }

            removeOpenListeners();
            m_globalListeners.configPreReload.reset();
            m_globalListeners.swipeBegin.reset();
            m_globalListeners.swipeUpdate.reset();
            m_globalListeners.swipeEnd.reset();
            m_globalListeners.pinchBegin.reset();
            m_globalListeners.pinchUpdate.reset();
            m_globalListeners.pinchEnd.reset();
            m_swipeFilter = {};
            m_pinchFilter = {};

            if (m_windowAtHook) {
                HyprlandAPI::removeFunctionHook(m_handle, m_windowAtHook);
                m_windowAtHook = nullptr;
            }
            g_origWindowAt = nullptr;
            g_filterHit    = nullptr;
            if (g_implInstance == this)
                g_implInstance = nullptr;

            disarmWatch();
            if (m_watchTimer) {
                if (g_pEventLoopManager && m_watchTimer->armed())
                    m_watchTimer->updateTimeout(std::nullopt);
                if (g_pEventLoopManager)
                    g_pEventLoopManager->removeTimer(m_watchTimer);
                m_watchTimer.reset();
            }

            clearCaches();
            m_sessions.clear();
            m_zOrder.clear();
            m_previousFocus.reset();
            m_pendingFocus.reset();
            m_phase = EPhase::Closed;
        }

        void toggle() {
            if (m_phase == EPhase::Closed || m_phase == EPhase::Closing)
                open();
            else
                close();
        }

        void open() {
            if (m_phase == EPhase::Open)
                return;

            if (m_phase == EPhase::Closing) {
                if (m_cleanupLock)
                    m_cleanupLock.reset();

                m_phase                  = EPhase::Open;
                m_restoreFocusOnFinalize = false;
                m_pendingFocus.reset();

                const auto settings = getSettings();
                applyOpenPositions(settings.animate);
                updateHitBoxes();
                m_phase         = EPhase::Open;
                m_pointerSynced = false;
                installPositionGuards();
                activateFastHitTest();
                if (!settings.animate)
                    syncPointerFocus();
                armWatch();
                return;
            }

            if (m_cleanupLock)
                m_cleanupLock.reset();
            removeOpenListeners();

            const auto settings = getSettings();
            const auto cursor   = g_pInputManager ? g_pInputManager->getMouseCoordsInternal() : Vector2D{};
            const auto cursorMon = State::monitorState()->query().vec(cursor).run();

            std::vector<PHLMONITOR> monitors;
            if (settings.allMonitors) {
                for (const auto& mon : State::monitorState()->monitors()) {
                    if (mon && mon->m_enabled)
                        monitors.push_back(mon);
                }
            } else if (cursorMon) {
                monitors.push_back(cursorMon);
            }

            std::vector<SSession> sessions;

            for (const auto& mon : monitors) {
                if (!mon || !mon->m_activeWorkspace || mon->m_activeSpecialWorkspace)
                    continue;

                const auto ws = mon->m_activeWorkspace;

                auto windows = collectWindows(mon, ws);
                if (windows.empty())
                    continue;

                CBox box{mon->m_position, mon->m_size};
                if (settings.respectReserved && ws->space()) {
                    const auto WORKAREA = ws->space()->workArea();
                    if (WORKAREA.width > 0 && WORKAREA.height > 0)
                        box = WORKAREA;
                }

                if (box.width <= 0 || box.height <= 0)
                    continue;

                std::vector<WindowBox> boxes;
                boxes.reserve(windows.size());
                for (std::size_t i = 0; i < windows.size(); ++i) {
                    const auto CURRENT = windows[i]->geometricBox(Desktop::View::IGeometric::GEOMETRIC_CURRENT);
                    boxes.push_back({.id = i,
                                     .cx = CURRENT.x + CURRENT.width / 2.0,
                                     .cy = CURRENT.y + CURRENT.height / 2.0,
                                     .w  = std::max(1.0, CURRENT.width),
                                     .h  = std::max(1.0, CURRENT.height)});
                }

                const auto placements = computeSlots({.x = box.x, .y = box.y, .w = box.width, .h = box.height}, settings.revealPx, boxes);
                if (placements.size() != windows.size())
                    continue;

                SSession session{.monitor = mon};
                session.windows.reserve(windows.size());
                for (std::size_t i = 0; i < windows.size(); ++i) {
                    const auto CURRENT     = windows[i]->geometricBox(Desktop::View::IGeometric::GEOMETRIC_CURRENT);
                    const auto ORIGINALPOS = windows[i]->position(Desktop::View::IGeometric::GEOMETRIC_GOAL);
                    auto       lb          = windows[i]->layoutBox();
                    const auto LAYOUTPOS   = (lb.width > 0 && lb.height > 0) ? lb.pos() : CURRENT.pos();

                    const CBox TARGETBOX{Vector2D{placements[i].x, placements[i].y}, CURRENT.size()};

                    session.windows.push_back({.window       = windows[i],
                                               .originalPos  = ORIGINALPOS,
                                               .layoutBoxPos = LAYOUTPOS,
                                               .peekPos      = Vector2D{placements[i].x, placements[i].y},
                                               .closePos     = ORIGINALPOS,
                                               .hitBox       = TARGETBOX,
                                               .slot         = placements[i].slot});
                }

                sessions.push_back(std::move(session));
            }

            if (sessions.empty()) {
                m_sessions.clear();
                m_zOrder.clear();
                return;
            }

            m_sessions = std::move(sessions);
            m_reassertCount = 0;
            buildCaches();

            m_zOrder.clear();
            for (const auto& w : Desktop::windowState()->windows()) {
                if (w && m_peekSet.contains(w.get()))
                    m_zOrder.emplace_back(w);
            }

            m_previousFocus = Desktop::focusState()->window();
            m_pendingFocus.reset();
            m_restoreFocusOnFinalize = false;

            applyOpenPositions(settings.animate);
            raisePeekOrder();
            rebuildHitOrderBySlots();
            updateHitBoxes();

            m_phase         = EPhase::Open;
            m_pointerSynced = false;
            installPositionGuards();
            activateFastHitTest();

            if (!settings.animate)
                syncPointerFocus();

            registerOpenListeners(settings.closeOnEscape);
            armWatch();

            std::size_t windowCount = 0;
            for (const auto& session : m_sessions)
                windowCount += session.windows.size();
            LOG(Log::INFO, "[peek] opened: {} monitor(s), {} window(s), reveal={}", m_sessions.size(), windowCount, settings.revealPx);
        }

        void close() {
            requestClose(false, true, nullptr, "explicit close");
        }

        void buildCaches() {
            m_peekSet.clear();
            m_recordMap.clear();
            m_peekMonitors.clear();
            m_hitOrder.clear();
            m_hitOrderDirty = true;

            for (auto& session : m_sessions) {
                if (const auto MON = session.monitor.lock(); MON)
                    m_peekMonitors.insert(MON->m_id);

                for (auto& record : session.windows) {
                    if (const auto WINDOW = record.window.lock(); WINDOW) {
                        m_peekSet.insert(WINDOW.get());
                        m_recordMap[WINDOW.get()] = &record;
                    }
                }
            }
        }

        void clearCaches() {
            g_fastHit   = nullptr;
            g_filterHit = nullptr;
            m_peekSet.clear();
            m_recordMap.clear();
            m_peekMonitors.clear();
            m_hitOrder.clear();
            m_hitOrderDirty = false;
        }

        void rebuildHitOrderBySlots() {
            m_hitOrder.clear();

            for (auto& session : m_sessions) {
                std::vector<SWindowRecord*> records;
                records.reserve(session.windows.size());
                for (auto& record : session.windows) {
                    if (record.window.lock())
                        records.push_back(&record);
                }

                // raisePeekOrder() leaves slot 0 on top, so ascending slots is top-to-bottom.
                std::stable_sort(records.begin(), records.end(), [](const SWindowRecord* a, const SWindowRecord* b) { return a->slot < b->slot; });
                m_hitOrder.insert(m_hitOrder.end(), records.begin(), records.end());
            }

            m_hitOrderDirty = false;
        }

        void rebuildHitOrderFromWindowState() {
            m_hitOrder.clear();

            const auto& WINDOWS = Desktop::windowState()->windows();
            for (auto it = WINDOWS.rbegin(); it != WINDOWS.rend(); ++it) {
                if (const auto RECORD = recordFor(*it); RECORD)
                    m_hitOrder.push_back(RECORD);
            }

            m_hitOrderDirty = false;
        }

        void updateHitBoxes() {
            for (auto& session : m_sessions) {
                for (auto& record : session.windows) {
                    const auto WINDOW = record.window.lock();
                    if (!WINDOW || !WINDOW->mapped())
                        continue;

                    record.hitBox = WINDOW->getWindowMainSurfaceBox();
                    record.hitBox.expand(2.0); // include the visible border without costing a decoration lookup
                }
            }

            // Refresh the cached stacking order once per tick, not once per hit test.
            rebuildHitOrderFromWindowState();
        }

        void installPositionGuards() {
            for (auto& session : m_sessions) {
                for (auto& record : session.windows) {
                    const auto WINDOW = record.window.lock();
                    if (!WINDOW)
                        continue;

                    auto& anim = WINDOW->positionAnimation();
                    if (!anim)
                        continue;

                    auto* RECORD = &record;
                    anim->setCallbackOnBegin(
                        [this, RECORD](auto) {
                            if (m_phase != EPhase::Open)
                                return;

                            const auto W = RECORD->window.lock();
                            if (!W)
                                return;

                            auto& A = W->positionAnimation();
                            if (!A)
                                return;

                            if (std::abs(A->goal().x - RECORD->peekPos.x) <= EPS && std::abs(A->goal().y - RECORD->peekPos.y) <= EPS)
                                return;

                            // The layout (or a focus change) reasserted a goal. Warp back in the
                            // same call stack so there is no visible close/open twitch.
                            ++m_reassertCount;
                            A->setValueAndWarp(RECORD->peekPos);
                        },
                        false);
                }
            }
        }

        void clearPositionGuards() {
            for (auto& session : m_sessions) {
                for (auto& record : session.windows) {
                    const auto WINDOW = record.window.lock();
                    if (!WINDOW)
                        continue;
                    if (auto& anim = WINDOW->positionAnimation(); anim)
                        anim->setCallbackOnBegin(nullptr, false);
                }
            }
        }

        void activateFastHitTest() {
            g_fastHit = [](void* self, const Vector2D& pos, uint16_t properties, PHLWINDOW ignore, PHLWINDOW& out) -> bool {
                return static_cast<SImpl*>(self)->tryFastWindowAt(pos, properties, ignore, out);
            };
            g_filterHit = [](void* self, PHLWINDOW original, const Vector2D& pos, uint16_t properties, PHLWINDOW ignore) -> PHLWINDOW {
                return static_cast<SImpl*>(self)->filterWindowAt(original, pos, properties, ignore);
            };
        }

        SWindowRecord* recordFor(PHLWINDOW window) const {
            const auto IT = m_recordMap.find(window.get());
            return IT == m_recordMap.end() ? nullptr : IT->second;
        }

        bool tryFastWindowAt(const Vector2D& pos, uint16_t properties, PHLWINDOW ignore, PHLWINDOW& out) {
            if (m_phase == EPhase::Closed || m_peekMonitors.empty())
                return false;

            const auto MON = State::monitorState()->query().vec(pos).run();
            if (!MON || !m_peekMonitors.contains(MON->m_id))
                return false;

            // Only take the fast path if every visible window on this monitor is one we moved.
            // If an extra window (override-redirect, special, etc.) is present, use the
            // compositor's hit test so behavior is unchanged.
            for (const auto& w : Desktop::windowState()->windows()) {
                if (!w || !w->mapped() || w->isHidden())
                    continue;
                if (w->m_monitor.lock() != MON)
                    continue;

                const bool PINNED = sc<bool>(w->m_state & Desktop::View::WINDOW_STATE_PINNED);
                if (!PINNED && (!w->m_workspace || !w->m_workspace->visible()))
                    continue;

                if (!m_peekSet.contains(w.get()))
                    return false;
            }

            if (m_hitOrderDirty)
                rebuildHitOrderFromWindowState();

            // A window popup (e.g. a client menu) must go through the compositor's popup-aware
            // hit test, not the strip boxes.
            for (const auto* record : m_hitOrder) {
                const auto WINDOW = record->window.lock();
                if (WINDOW && WINDOW->hasPopupAt(pos))
                    return false;
            }

            out = hitPeekWindowCached(pos, properties, ignore);
            return true;
        }

        PHLWINDOW hitPeekWindowCached(const Vector2D& pos, uint16_t properties, PHLWINDOW ignore) {
            if (m_hitOrderDirty)
                rebuildHitOrderFromWindowState();

            for (const auto* record : m_hitOrder) {
                const auto WINDOW = record->window.lock();
                if (!WINDOW || WINDOW == ignore || !WINDOW->mapped() || WINDOW->isHidden() || !WINDOW->acceptsInput())
                    continue;
                if ((properties & Desktop::View::FLOATING_ONLY) && !WINDOW->isFloating())
                    continue;
                if (record->hitBox.containsPoint(pos))
                    return WINDOW;
            }

            return nullptr;
        }

        std::string status() const {
            const char* phase = m_phase == EPhase::Closed ? "closed" : m_phase == EPhase::Open ? "open" : "closing";
            std::size_t windows = 0;
            for (const auto& session : m_sessions) {
                for (const auto& record : session.windows) {
                    if (record.window.lock())
                        ++windows;
                }
            }
            return std::format("phase={} windows={} reasserts={} last_close={}\n", phase, windows, m_reassertCount, m_lastCloseReason);
        }

        void onConfigPreReload() {
            m_swipeFilter = {};
            m_pinchFilter = {};

            if (m_phase == EPhase::Closed)
                return;

            if (m_phase == EPhase::Open) {
                requestClose(true, false, nullptr, "config reload");
                return;
            }

            // Already closing: finish synchronously before the animation tree is reset.
            warpAllToRestore();
            m_restoreFocusOnFinalize = false;
            m_pendingFocus.reset();
            finalize();
        }

        void requestClose(bool snap, bool restoreFocus, PHLWINDOW target, const char* reason = "explicit") {
            if (m_phase != EPhase::Open)
                return;

            m_phase                  = EPhase::Closing;
            m_restoreFocusOnFinalize = restoreFocus;
            m_pendingFocus           = target ? target : m_previousFocus;
            m_closeAnimate           = !snap && getSettings().animate;
            m_closeStarted           = std::chrono::steady_clock::now();
            m_lastCloseReason        = reason;
            LOG(Log::INFO, "[peek] closing: snap={} animate={} restoreFocus={} reason={}", snap, m_closeAnimate, restoreFocus, reason);

            if (!m_closeAnimate) {
                warpAllToRestore();
                finalize();
                return;
            }

            for (auto& session : m_sessions) {
                for (auto& record : session.windows) {
                    const auto WINDOW = record.window.lock();
                    if (!WINDOW || !WINDOW->mapped())
                        continue;

                    const auto DEST = restoreDestination(record);
                    if (!DEST)
                        continue;

                    record.closePos = *DEST;

                    WINDOW->presentation().setAnimationsToMove();
                    if (auto& anim = WINDOW->positionAnimation(); anim)
                        *anim = *DEST;
                }
            }
        }

        void finalize(bool schedule = true) {
            if (m_phase == EPhase::Closed)
                return;

            LOG(Log::INFO, "[peek] finalized (restoreFocus={})", m_restoreFocusOnFinalize);
            m_phase = EPhase::Closed;

            restoreZOrder();

            if (m_restoreFocusOnFinalize)
                focusPending();

            clearPositionGuards();
            clearCaches();
            m_sessions.clear();
            m_zOrder.clear();
            m_previousFocus.reset();
            m_pendingFocus.reset();
            m_restoreFocusOnFinalize = false;
            m_pointerSynced          = false;

            disarmWatch();

            if (schedule)
                scheduleCleanup();
            else
                removeOpenListeners();
        }

        void armWatch() {
            if (m_watchTimer && g_pEventLoopManager)
                m_watchTimer->updateTimeout(std::chrono::milliseconds(16));
        }

        void disarmWatch() {
            if (m_watchTimer && g_pEventLoopManager && m_watchTimer->armed())
                m_watchTimer->updateTimeout(std::nullopt);
        }

        void onWatchTimer() {
            onTick();
            if (m_phase != EPhase::Closed)
                armWatch();
        }

        void onTick() {
            if (m_phase == EPhase::Closed)
                return;

            if (m_phase == EPhase::Open) {
                for (const auto& session : m_sessions) {
                    for (const auto& record : session.windows) {
                        const auto WINDOW = record.window.lock();
                        if (!WINDOW || !WINDOW->mapped()) {
                            LOG(Log::INFO, "[peek] auto-close: window gone");
                            requestClose(true, false, nullptr, "window gone");
                            return;
                        }

                        if (const auto GROUP = WINDOW->grouping().group(); GROUP && GROUP->current() != WINDOW) {
                            LOG(Log::INFO, "[peek] auto-close: group current changed");
                            requestClose(true, false, nullptr, "group current changed");
                            return;
                        }

                        const auto LB = WINDOW->layoutBox();
                        if (LB.width > 0 && LB.height > 0 &&
                            (std::abs(LB.x - record.layoutBoxPos.x) > EPS || std::abs(LB.y - record.layoutBoxPos.y) > EPS)) {
                            LOG(Log::INFO, "[peek] auto-close: layout box changed from {},{} to {},{}", record.layoutBoxPos.x, record.layoutBoxPos.y, LB.x, LB.y);
                            requestClose(true, false, nullptr, "layout box changed");
                            return;
                        }

                        if (const auto& ANIM = WINDOW->positionAnimation(); ANIM &&
                            (std::abs(ANIM->goal().x - record.peekPos.x) > EPS || std::abs(ANIM->goal().y - record.peekPos.y) > EPS)) {
                            // The layout target did not move, but something reasserted a position
                            // goal anyway (focus changes and some layouts do this). Snap back to
                            // the strip immediately so the reassertion is not visible as a jitter.
                            LOG(Log::DEBUG, "[peek] re-applying peek position after goal change from {},{} to {},{}", record.peekPos.x, record.peekPos.y, ANIM->goal().x,
                                ANIM->goal().y);
                            ANIM->setValueAndWarp(record.peekPos);
                        }
                    }
                }

                updateHitBoxes();

                if (!m_pointerSynced) {
                    bool animating = false;
                    for (const auto& session : m_sessions) {
                        for (const auto& record : session.windows) {
                            const auto WINDOW = record.window.lock();
                            if (!WINDOW || !WINDOW->mapped())
                                continue;
                            const auto& ANIM = WINDOW->positionAnimation();
                            if (ANIM && ANIM->isBeingAnimated()) {
                                animating = true;
                                break;
                            }
                        }
                        if (animating)
                            break;
                    }

                    if (!animating)
                        syncPointerFocus();
                }

                return;
            }

            if (std::chrono::steady_clock::now() - m_closeStarted > CLOSE_TIMEOUT) {
                warpAllToRestore();
                finalize();
                return;
            }

            bool anyAlive = false;
            bool allDone  = true;

            for (auto& session : m_sessions) {
                for (auto& record : session.windows) {
                    const auto WINDOW = record.window.lock();
                    if (!WINDOW || !WINDOW->mapped())
                        continue;

                    anyAlive = true;

                    const auto& ANIM = WINDOW->positionAnimation();
                    if (!ANIM)
                        continue;

                    // If the layout engine retargeted the window during the close, adopt its
                    // new goal instead of fighting it.
                    if (std::abs(ANIM->goal().x - record.closePos.x) > EPS || std::abs(ANIM->goal().y - record.closePos.y) > EPS)
                        record.closePos = ANIM->goal();

                    if (ANIM->isBeingAnimated())
                        allDone = false;
                }
            }

            updateHitBoxes();

            if (!anyAlive || allDone)
                finalize();
        }

        void onMouseButton(IPointer::SButtonEvent event, Event::SCallbackInfo& info) {
            if (m_phase != EPhase::Open)
                return;
            if (event.state != WL_POINTER_BUTTON_STATE_PRESSED)
                return;

            const auto cursor = g_pInputManager->getMouseCoordsInternal();
            const auto mon    = State::monitorState()->query().vec(cursor).run();
            if (!mon)
                return;

            if (layerBlocks(mon, cursor))
                return;

            if (const auto TARGET = windowAt(cursor); TARGET) {
                if (event.button != BTN_LEFT) {
                    LOG(Log::DEBUG, "[peek] non-left click {} on strip, passing to window", event.button);
                    m_hitOrderDirty = true;
                    return; // let right/middle clicks reach the window
                }

                info.cancelled = true;
                requestClose(false, true, TARGET, "click window");
                return;
            }

            const auto settings = getSettings();
            if (settings.emptyClick == "close") {
                info.cancelled = true;
                requestClose(false, true, nullptr, "empty click close");
                return;
            }

            // Clicking the desktop should give its layer keyboard focus immediately, even if
            // the pointer did not move after Peek opened. This is what makes rename/type work.
            focusDesktopLayer(mon, cursor, settings.desktopNamespace);
        }

        void onKey(IKeyboard::SKeyEvent event, Event::SCallbackInfo& info) {
            if (m_phase != EPhase::Open)
                return;
            if (event.state != WL_KEYBOARD_KEY_STATE_PRESSED)
                return;
            if (event.keycode != KEY_ESC)
                return;

            if (layerHasKeyboardFocus())
                return;

            info.cancelled = true;
            requestClose(false, true, nullptr, "escape");
        }

        static std::string swipeDirection(const Vector2D& delta) {
            if (std::abs(delta.x) > std::abs(delta.y))
                return delta.x < 0 ? "left" : "right";
            return delta.y < 0 ? "up" : "down";
        }

        static bool specMatchesDirection(const GestureSpec& spec, const std::string& direction) {
            if (spec.direction == "any" || spec.direction == direction)
                return true;
            if (spec.direction == "horizontal" && (direction == "left" || direction == "right"))
                return true;
            if (spec.direction == "vertical" && (direction == "up" || direction == "down"))
                return true;
            return false;
        }

        void onSwipeBegin(const IPointer::SSwipeBeginEvent& event, Event::SCallbackInfo& info) {
            m_swipeFilter = {};
            m_swipeFilter.active  = true;
            m_swipeFilter.fingers = static_cast<int>(event.fingers);

            const auto settings = getSettings();
            if (!settings.suppressGestures) {
                m_swipeFilter.active = false;
                return;
            }

            // Let a gesture that started before Peek opened finish; otherwise opening Peek
            // with the gesture itself would cut off its own tail.
            if (m_phase == EPhase::Closed) {
                m_swipeFilter.exempt = true;
                return;
            }

            bool fingersAllowed = false;
            bool anyDirection   = false;
            for (const auto& spec : settings.gestureAllow) {
                if (spec.fingers != static_cast<int>(event.fingers))
                    continue;
                fingersAllowed = true;
                if (spec.direction == "any")
                    anyDirection = true;
            }

            if (!fingersAllowed) {
                m_swipeFilter.blocked = true;
                info.cancelled        = true;
                return;
            }

            m_swipeFilter.specs          = settings.gestureAllow;
            m_swipeFilter.beginForwarded = true;
            m_swipeFilter.allow          = anyDirection;
            m_swipeFilter.needsDirection = !anyDirection;
        }

        void onSwipeUpdate(const IPointer::SSwipeUpdateEvent& event, Event::SCallbackInfo& info) {
            if (!m_swipeFilter.active)
                return;

            if (m_swipeFilter.exempt || m_swipeFilter.allow)
                return;

            if (m_swipeFilter.blocked) {
                info.cancelled = true;
                return;
            }

            if (!m_swipeFilter.needsDirection)
                return;

            m_swipeFilter.totalDelta += event.delta;

            // Match Hyprland's own 5 px start threshold. Updates below it cannot have
            // started the gesture manager yet, so passing them is safe.
            if (std::abs(m_swipeFilter.totalDelta.x) < 5.0 && std::abs(m_swipeFilter.totalDelta.y) < 5.0)
                return;

            const auto direction = swipeDirection(m_swipeFilter.totalDelta);
            for (const auto& spec : m_swipeFilter.specs) {
                if (spec.fingers != m_swipeFilter.fingers)
                    continue;
                if (specMatchesDirection(spec, direction)) {
                    m_swipeFilter.allow          = true;
                    m_swipeFilter.needsDirection = false;
                    return;
                }
            }

            m_swipeFilter.blocked = true;
            info.cancelled        = true;
        }

        void onSwipeEnd(const IPointer::SSwipeEndEvent&, Event::SCallbackInfo& info) {
            if (!m_swipeFilter.active)
                return;

            if (!m_swipeFilter.exempt && !m_swipeFilter.allow && !m_swipeFilter.beginForwarded)
                info.cancelled = true;

            m_swipeFilter = {};
        }

        void onPinchBegin(const IPointer::SPinchBeginEvent& event, Event::SCallbackInfo& info) {
            m_pinchFilter = {};
            m_pinchFilter.active  = true;
            m_pinchFilter.fingers = static_cast<int>(event.fingers);

            const auto settings = getSettings();
            if (!settings.suppressGestures) {
                m_pinchFilter.active = false;
                return;
            }

            if (m_phase == EPhase::Closed) {
                m_pinchFilter.exempt = true;
                return;
            }

            bool allowAnyDirection = false;
            bool needsDirection    = false;
            for (const auto& spec : settings.gestureAllow) {
                if (spec.fingers != static_cast<int>(event.fingers))
                    continue;

                if (spec.direction == "any" || spec.direction == "pinch") {
                    allowAnyDirection = true;
                    break;
                }

                if (spec.direction == "pinchin" || spec.direction == "pinchout")
                    needsDirection = true;
            }

            if (!allowAnyDirection && !needsDirection) {
                m_pinchFilter.blocked = true;
                info.cancelled        = true;
                return;
            }

            m_pinchFilter.specs          = settings.gestureAllow;
            m_pinchFilter.beginForwarded = true;
            m_pinchFilter.allow          = allowAnyDirection;
            m_pinchFilter.needsDirection = !allowAnyDirection;
        }

        void onPinchUpdate(const IPointer::SPinchUpdateEvent& event, Event::SCallbackInfo& info) {
            if (!m_pinchFilter.active)
                return;
            if (m_pinchFilter.exempt || m_pinchFilter.allow)
                return;
            if (m_pinchFilter.blocked) {
                info.cancelled = true;
                return;
            }
            if (!m_pinchFilter.needsDirection)
                return;

            // Match Hyprland's own pinch threshold and naming.
            if (std::abs(event.scale - 1.F) < 0.1F)
                return;

            const std::string direction = event.scale < 1.F ? "pinchout" : "pinchin";
            for (const auto& spec : m_pinchFilter.specs) {
                if (spec.fingers != m_pinchFilter.fingers)
                    continue;
                if (spec.direction == "any" || spec.direction == "pinch" || spec.direction == direction) {
                    m_pinchFilter.allow          = true;
                    m_pinchFilter.needsDirection = false;
                    return;
                }
            }

            m_pinchFilter.blocked = true;
            info.cancelled        = true;
        }

        void onPinchEnd(const IPointer::SPinchEndEvent&, Event::SCallbackInfo& info) {
            if (!m_pinchFilter.active)
                return;

            if (!m_pinchFilter.exempt && !m_pinchFilter.allow && !m_pinchFilter.beginForwarded)
                info.cancelled = true;

            m_pinchFilter = {};
        }

        void registerOpenListeners(bool closeOnEscape) {
            auto& bus = Event::bus()->m_events;

            m_openListeners.mouse = bus.input.mouse.button.listen([this](IPointer::SButtonEvent event, Event::SCallbackInfo& info) { onMouseButton(event, info); });
            if (closeOnEscape)
                m_openListeners.key = bus.input.keyboard.key.listen([this](IKeyboard::SKeyEvent event, Event::SCallbackInfo& info) { onKey(event, info); });

            m_openListeners.windowOpen = bus.window.openEarly.listen([this](const PHLWINDOW&) { autoClose("window opened"); });
            m_openListeners.windowClose = bus.window.close.listen([this](const PHLWINDOW&) { autoClose("window closed"); });
            m_openListeners.windowDestroy = bus.window.destroy.listen([this](const PHLWINDOWREF&) { autoClose("window destroyed"); });
            m_openListeners.windowFullscreen = bus.window.fullscreen.listen([this](const PHLWINDOW&) { autoClose("fullscreen changed"); });
            m_openListeners.windowPin = bus.window.pin.listen([this](const PHLWINDOW&) { autoClose("pin changed"); });
            m_openListeners.windowFloating = bus.window.floating.listen([this](const PHLWINDOW&) { autoClose("floating changed"); });
            m_openListeners.windowMoveToWorkspace = bus.window.moveToWorkspace.listen([this](const PHLWINDOW&, PHLWORKSPACE) { autoClose("window moved workspace"); });

            m_openListeners.workspaceActive = bus.workspace.active.listen([this](const PHLWORKSPACE&) { autoClose("workspace changed"); });
            m_openListeners.workspaceSpecialActive = bus.workspace.specialActive.listen([this](const PHLWORKSPACE&, const PHLMONITOR&) { autoClose("special workspace changed"); });
            m_openListeners.workspaceMoveToMonitor = bus.workspace.moveToMonitor.listen([this](const PHLWORKSPACE&, const PHLMONITOR&) { autoClose("workspace moved monitor"); });

            m_openListeners.monitorAdded = bus.monitor.added.listen([this](const PHLMONITOR&) { autoClose("monitor added"); });
            m_openListeners.monitorRemoved = bus.monitor.removed.listen([this](const PHLMONITOR&) { autoClose("monitor removed"); });
            m_openListeners.monitorLayoutChanged = bus.monitor.layoutChanged.listen([this] { autoClose("monitor layout changed"); });
        }

        void removeOpenListeners() {
            m_openListeners.mouse.reset();
            m_openListeners.key.reset();

            m_openListeners.windowOpen.reset();
            m_openListeners.windowClose.reset();
            m_openListeners.windowDestroy.reset();
            m_openListeners.windowFullscreen.reset();
            m_openListeners.windowPin.reset();
            m_openListeners.windowFloating.reset();
            m_openListeners.windowMoveToWorkspace.reset();

            m_openListeners.workspaceActive.reset();
            m_openListeners.workspaceSpecialActive.reset();
            m_openListeners.workspaceMoveToMonitor.reset();

            m_openListeners.monitorAdded.reset();
            m_openListeners.monitorRemoved.reset();
            m_openListeners.monitorLayoutChanged.reset();
        }

        void scheduleCleanup() {
            if (m_cleanupLock)
                m_cleanupLock.reset();

            if (!g_pEventLoopManager) {
                removeOpenListeners();
                return;
            }

            m_cleanupLock = g_pEventLoopManager->doLaterLock([this] { removeOpenListeners(); });
        }

        void autoClose(const char* why) {
            if (m_phase != EPhase::Open)
                return;
            LOG(Log::INFO, "[peek] auto-close: {}", why);
            requestClose(true, false, nullptr, why);
        }

        std::vector<PHLWINDOW> collectWindows(PHLMONITOR monitor, PHLWORKSPACE ws) const {
            std::vector<PHLWINDOW> out;

            for (const auto& w : Desktop::windowState()->windows()) {
                if (!w || !w->mapped() || w->isHidden())
                    continue;
                if (w->onSpecialWorkspace())
                    continue;

                const bool PINNED = sc<bool>(w->m_state & Desktop::View::WINDOW_STATE_PINNED);

                // Pinned windows render across workspaces; include them if they are visible
                // on this monitor even when their stored workspace is not the active one.
                if (w->m_workspace != ws) {
                    if (!PINNED || w->m_monitor.lock() != monitor)
                        continue;
                }

                if (const auto GROUP = w->grouping().group(); GROUP && GROUP->current() != w)
                    continue;

                const auto BOX = w->geometricBox(Desktop::View::IGeometric::GEOMETRIC_CURRENT);
                if (BOX.width <= 0 || BOX.height <= 0)
                    continue;

                out.push_back(w);
            }

            return out;
        }

        void applyOpenPositions(bool animate) {
            for (auto& session : m_sessions) {
                for (auto& record : session.windows) {
                    const auto WINDOW = record.window.lock();
                    if (!WINDOW || !WINDOW->mapped())
                        continue;

                    WINDOW->presentation().setAnimationsToMove();
                    if (auto& anim = WINDOW->positionAnimation(); anim) {
                        if (animate)
                            *anim = record.peekPos;
                        else
                            anim->setValueAndWarp(record.peekPos);
                    }
                }
            }
        }

        void raisePeekOrder() {
            for (auto& session : m_sessions) {
                std::vector<SWindowRecord*> records;
                records.reserve(session.windows.size());
                for (auto& record : session.windows) {
                    if (record.window.lock())
                        records.push_back(&record);
                }

                std::stable_sort(records.begin(), records.end(), [](const SWindowRecord* a, const SWindowRecord* b) { return a->slot > b->slot; });

                for (const auto* record : records) {
                    if (const auto WINDOW = record->window.lock(); WINDOW && WINDOW->mapped())
                        Desktop::windowState()->raise(WINDOW);
                }
            }
        }

        void restoreZOrder() {
            for (const auto& ref : m_zOrder) {
                const auto WINDOW = ref.lock();
                if (WINDOW && WINDOW->mapped() && !WINDOW->isHidden())
                    Desktop::windowState()->raise(WINDOW);
            }
            m_zOrder.clear();
        }

        std::optional<Vector2D> restoreDestination(const SWindowRecord& record) const {
            const auto WINDOW = record.window.lock();
            if (!WINDOW)
                return std::nullopt;

            // If the layout engine already changed the goal away from our Peek position,
            // its newer goal is the authoritative one. Otherwise restore the exact box
            // the window had before Peek (layoutBox() omits border extents and is off by
            // a pixel or two).
            if (const auto& ANIM = WINDOW->positionAnimation(); ANIM &&
                (std::abs(ANIM->goal().x - record.peekPos.x) > EPS || std::abs(ANIM->goal().y - record.peekPos.y) > EPS))
                return ANIM->goal();

            return record.originalPos;
        }

        void warpAllToRestore() {
            for (auto& session : m_sessions) {
                for (auto& record : session.windows) {
                    const auto WINDOW = record.window.lock();
                    if (!WINDOW || !WINDOW->mapped())
                        continue;

                    const auto DEST = restoreDestination(record);
                    if (!DEST)
                        continue;

                    record.closePos = *DEST;

                    if (auto& anim = WINDOW->positionAnimation(); anim)
                        anim->setValueAndWarp(*DEST);
                }
            }
        }

        void focusPending() {
            const auto WINDOW = m_pendingFocus.lock();
            if (!WINDOW || !WINDOW->mapped())
                return;

            const auto MON    = WINDOW->m_monitor.lock();
            const bool PINNED = sc<bool>(WINDOW->m_state & Desktop::View::WINDOW_STATE_PINNED);
            if (MON && !PINNED && WINDOW->m_workspace && WINDOW->m_workspace != MON->m_activeWorkspace)
                return;

            Desktop::focusState()->fullWindowFocus(WINDOW, Desktop::FOCUS_REASON_KEYBIND);
        }

        void syncPointerFocus() {
            if (g_pInputManager)
                g_pInputManager->refocusPointer();
            m_pointerSynced = true;
        }

        PHLWINDOW filterWindowAt(PHLWINDOW original, const Vector2D& pos, uint16_t properties, PHLWINDOW ignore) {
            if (m_phase == EPhase::Closed)
                return original;

            if (original && !m_peekSet.contains(original.get()))
                return original;

            if (original && original->hasPopupAt(pos))
                return original;

            if (const auto PEEK = hitPeekWindowCached(pos, properties, ignore); PEEK)
                return PEEK;

            // The normal hit test found a displaced window at its layout position. Suppress it.
            return nullptr;
        }

        void focusDesktopLayer(PHLMONITOR monitor, const Vector2D& pos, const std::string& desktopNamespace) const {
            if (!monitor || desktopNamespace.empty())
                return;

            static constexpr std::size_t LAYERS[] = {LAYER_BOTTOM, LAYER_BACKGROUND};

            for (const auto layer : LAYERS) {
                Vector2D local;
                PHLLS    found;
                const auto SURFACE = Desktop::viewState()->hitTest().layerSurfaceAt(pos, &monitor->m_layerSurfaceLayers[layer], &local, &found);
                if (!SURFACE || !found || found->m_namespace != desktopNamespace)
                    continue;

                // Clicking the desktop clears the active window (as Hyprland normally does
                // for desktop surfaces), then focuses the layer. Clearing the active window
                // also stops focus-following layouts such as scrolling from moving the view.
                if (Desktop::focusState()->window())
                    Desktop::focusState()->rawWindowFocus(nullptr, Desktop::FOCUS_REASON_DESKTOP_STATE_CHANGE);

                Desktop::focusState()->rawSurfaceFocus(SURFACE);
                LOG(Log::DEBUG, "[peek] focused desktop layer {}", found->m_namespace);
                return;
            }
        }

        bool layerBlocks(PHLMONITOR monitor, const Vector2D& pos) const {
            // Only top and overlay layers win over a displaced window. The bottom layer is
            // the desktop (hypr-desk), which must stay interactive.
            static constexpr std::size_t LAYERS[] = {LAYER_OVERLAY, LAYER_TOP};

            for (const auto layer : LAYERS) {
                Vector2D local;
                PHLLS    found;
                const auto SURFACE = Desktop::viewState()->hitTest().layerSurfaceAt(pos, &monitor->m_layerSurfaceLayers[layer], &local, &found);
                if (!SURFACE)
                    continue;

                if (found) {
                    LOG(Log::DEBUG, "[peek] press over layer {} ({}), passing through", found->m_namespace, layer);
                }
                return true;
            }

            return false;
        }

        bool layerHasKeyboardFocus() const {
            const auto SURFACE = Desktop::focusState()->surface();
            if (!SURFACE)
                return false;

            const auto WL = Desktop::View::CWLSurface::fromResource(SURFACE);
            if (!WL)
                return false;

            const auto VIEW = WL->view();
            if (!VIEW || VIEW->type() == Desktop::View::VIEW_TYPE_WINDOW)
                return false;

            if (VIEW->type() == Desktop::View::VIEW_TYPE_LAYER_SURFACE) {
                if (const auto LS = Desktop::View::CLayerSurface::fromView(VIEW); LS)
                    LOG(Log::DEBUG, "[peek] Escape left to focused layer {} (desktop_namespace={})", LS->m_namespace, getSettings().desktopNamespace);
            }

            return true;
        }

        PHLWINDOW windowAt(const Vector2D& pos) {
            return hitPeekWindowCached(pos, Desktop::View::RESERVED_EXTENTS | Desktop::View::INPUT_EXTENTS, nullptr);
        }
    };

    CPeek::CPeek() : m_impl(makeUnique<SImpl>()) {
        ;
    }

    CPeek::~CPeek() = default;

    bool CPeek::init(void* handle) {
        return m_impl->init(handle);
    }

    void CPeek::shutdown() {
        m_impl->shutdown();
    }

    void CPeek::toggle() {
        m_impl->toggle();
    }

    void CPeek::open() {
        m_impl->open();
    }

    void CPeek::close() {
        m_impl->close();
    }

    std::string CPeek::status() const {
        return m_impl->status();
    }

    void CPeek::onConfigPreReload() {
        m_impl->onConfigPreReload();
    }

} // namespace peek
