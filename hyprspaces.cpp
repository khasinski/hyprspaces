// hyprspaces: a macOS Mission Control-style overview for Hyprland. Shows the
// current space's windows side by side under a bar of all spaces, opened and
// closed by a finger-tracked touchpad swipe.
//
// SPDX-License-Identifier: BSD-3-Clause
#include <algorithm>
#include <chrono>
#include <cmath>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <string>
#include <vector>
#include <functional>
#include <memory>
#include <format>
#include <expected>
#include <span>
#include <array>
#include <unordered_map>
#include <ranges>
#include <any>
#include <variant>
#include <tuple>
#include <list>
#include <deque>
#include <mutex>
#include <thread>
#include <atomic>
#include <sstream>
#include <fstream>
#include <filesystem>
#include <iostream>

#define private public
#define protected public
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/render/OpenGL.hpp>
#undef private
#undef protected

#include <hyprland/src/plugins/PluginAPI.hpp>
#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/desktop/view/Window.hpp>
#include <hyprland/src/desktop/view/LayerSurface.hpp>
#include <hyprland/src/desktop/Workspace.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/state/WindowState.hpp>
#include <hyprland/src/state/WorkspaceState.hpp>
#include <hyprland/src/state/MonitorState.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/managers/input/InputManager.hpp>
#include <hyprland/src/managers/input/trackpad/TrackpadGestures.hpp>
#include <hyprland/src/managers/input/trackpad/gestures/ITrackpadGesture.hpp>
#include <hyprland/src/managers/fullscreen/FullscreenController.hpp>
#include <hyprland/src/managers/SessionLockManager.hpp>
#include <hyprland/src/config/shared/actions/ConfigActions.hpp>
#include <hyprland/src/config/ConfigValue.hpp>
#include <hyprland/src/render/pass/TexPassElement.hpp>
#include <hyprland/src/render/pass/RectPassElement.hpp>
#include <hyprland/src/render/pass/ClearPassElement.hpp>
#include <hyprland/src/helpers/time/Time.hpp>
#include <lua.hpp>
#include <linux/input-event-codes.h>

#ifndef HYPRSPACES_VERSION
#define HYPRSPACES_VERSION "0.2.0"
#endif

namespace {

// ---------------------------------------------------------------- tunables --
constexpr double GESTURE_DISTANCE = 260.0; // libinput units for a full open
constexpr double ANIM_SECONDS     = 0.32;
constexpr double BAR_TOP          = 14.0;
constexpr double BAR_THUMB_RATIO  = 0.105; // thumbnail height / monitor height
constexpr double BAR_GAP          = 22.0;
constexpr double BAR_LABEL_SPACE  = 30.0;
constexpr double AREA_MARGIN_X    = 56.0;
constexpr double AREA_MARGIN_TOP  = 26.0;
constexpr double AREA_MARGIN_BOT  = 64.0;
constexpr double SLOT_GAP         = 30.0;
constexpr double DIM_ALPHA        = 0.42;
constexpr double LIVE_OTHER_SECS  = 0.5; // refresh rate of non-target thumbnails
const CHyprColor ACCENT{0.27, 0.56, 1.0, 0.95};

double clockNow() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
double clamp01(double v) {
    return std::clamp(v, 0.0, 1.0);
}
double easeOut(double t) {
    t = clamp01(t);
    return 1.0 - std::pow(1.0 - t, 3.0);
}
double lerp(double a, double b, double t) {
    return a + (b - a) * t;
}
CBox lerpBox(const CBox& a, const CBox& b, double t) {
    return {lerp(a.x, b.x, t), lerp(a.y, b.y, t), lerp(a.w, b.w, t), lerp(a.h, b.h, t)};
}
CBox scaleAround(const CBox& b, double s) {
    return {b.x + b.w * (1 - s) / 2, b.y + b.h * (1 - s) / 2, b.w * s, b.h * s};
}
bool contains(const CBox& b, const Vector2D& p) {
    return p.x >= b.x && p.y >= b.y && p.x < b.x + b.w && p.y < b.y + b.h;
}

// ------------------------------------------------------------------- state --
struct SWin {
    PHLWINDOWREF             window;
    SP<Render::IFramebuffer> fb;
    double                   captured = -1;
    Vector2D                 size; // pixel size at the last capture
};

struct SSpace {
    PHLWORKSPACEREF ws;
    CBox            box; // logical, monitor-local, unshifted
    double          x = 0; // animated horizontal position while spaces are reordered
    std::string     label;
};

struct SSlot {
    PHLWINDOWREF window;
    CBox         goal;
    CBox         shown;
};

struct SState {
    bool            active = false;
    PHLMONITORREF   monitor;
    PHLWORKSPACEREF origin, target, returnTo, endpoint;
    PHLWINDOWREF    focusOnClose;

    double          p = 0;
    bool            animating = false;
    double          animFrom = 0, animTo = 0, animStart = 0, animDur = ANIM_SECONDS;

    bool            tracking = false;
    double          trackStart = 0, trackAcc = 0, lastDelta = 0;

    std::vector<SSpace>                     spaces;
    std::vector<SSlot>                      slots;
    double                                  barBottom = 0;
    double                                  targetChanged = 0;
    double                                  lastFrame = 0;

    bool                                    needLayers = true;
    double                                  openedAt   = 0;

    int                                     hoverSlot = -1, hoverSpace = -1, keySel = -1;
    bool                                    pressed = false, dragging = false;
    Vector2D                                pressPos;
    int                                     pressSlot = -1, pressSpace = -1;

    // spaces bar editing: the add button, close buttons and reordering by drag
    CBox                                    addBox;
    bool                                    hoverAdd = false, pressAdd = false;
    int                                     hoverClose = -1, pressClose = -1, closeFor = -1;
    bool                                    closeHeld = false; // after a close, until the pointer moves
    bool                                    spaceDragging = false;
    int                                     dropIndex = -1;
    Vector2D                                grabOffset;
    std::set<uint32_t>                      eatenKeys;
    bool                                    eatButtons = false;
    bool                                    oldDSBlocked = false;
    bool                                    finishing = false;

    // horizontal swipes while open switch the shown space
    bool                                    swipeDecided = false, swipeOwned = false;
    Vector2D                                swipeAcc;

    std::unordered_map<std::string, SP<Render::ITexture>> text;
    // Drives frames: Hyprland schedules none for us, and one requested while
    // a page flip is pending is dropped.
    CHyprSignalListener presented;
} S;

// Captures outlive one opening so the next one needs no allocations and has
// something to draw before its first refresh. Released a while after closing.
std::map<Desktop::View::CWindow*, SWin> g_wins;
SP<Render::IFramebuffer>                g_wallpaper, g_topLayers;
wl_event_source*                        g_releaseTimer = nullptr;
constexpr int                           RELEASE_MS     = 30000;

// Profiling: hl.plugin.hyprspaces.profile(true) writes frame stats per opening.
bool                g_profile = false;
std::vector<double> g_frameDts, g_captureMs;
int                 g_capturesThisFrame = 0;

// Spaces that stay alive while empty, like macOS desktops (see keep_spaces()).
std::vector<PHLWORKSPACE> g_kept;
int                       g_keepInitial = 0;
bool                      g_keepDone    = false;

// Lua function called after spaces were added, closed or renumbered.
lua_State* g_luaState = nullptr;
int        g_luaOnChange = LUA_NOREF;

std::vector<CHyprSignalListener> g_listeners;
std::vector<size_t>              g_boundFingers;
wl_event_source*                 g_finishTimer   = nullptr;
wl_event_source*                 g_watchdogTimer = nullptr;
double                           g_finishAt = 0, g_lastRender = 0;

// State log for diagnosing the live session (written while profiling).
void trace(const std::string& what) {
    if (!g_profile)
        return;
    const char*   dir = getenv("XDG_RUNTIME_DIR");
    std::ofstream out(std::string(dir ? dir : "/tmp") + "/hyprspaces-trace.txt", std::ios::app);
    out << std::format("{:.3f} {}\n", std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(), what);
}

// ----------------------------------------------------------------- queries --
PHLMONITOR mon() {
    return S.monitor.lock();
}

std::vector<PHLWORKSPACE> monitorSpaces(const PHLMONITOR& m) {
    std::vector<PHLWORKSPACE> out;
    for (const auto& ref : State::workspaceState()->workspaces()) {
        auto ws = ref.lock();
        if (!ws || ws->inert() || ws->m_isSpecialWorkspace || ws->m_id <= 0 || ws->m_monitor.lock() != m)
            continue;
        out.push_back(ws);
    }
    std::ranges::sort(out, [](const auto& a, const auto& b) { return a->m_id < b->m_id; });
    return out;
}

std::vector<PHLWINDOW> windowsOn(const PHLWORKSPACE& ws) {
    std::vector<PHLWINDOW> out;
    if (!ws)
        return out;
    for (const auto& w : Desktop::windowState()->windows()) {
        if (!w || !w->m_isMapped || w->isHidden() || w->m_pinned || w->m_workspace != ws)
            continue;
        out.push_back(w);
    }
    return out;
}

bool isFullscreenSpace(const PHLWORKSPACE& ws) {
    for (const auto& w : windowsOn(ws))
        if (Fullscreen::controller()->isFullscreen(w))
            return true;
    return false;
}

PHLWINDOW fullscreenWindowOf(const PHLWORKSPACE& ws) {
    for (const auto& w : windowsOn(ws))
        if (Fullscreen::controller()->isFullscreen(w))
            return w;
    return nullptr;
}

std::optional<WORKSPACEID> homeTag(const PHLWINDOW& w) {
    static const std::regex RE{"^exclusive-home-(\\d+)$"};
    for (const auto& tag : w->m_ruleApplicator->m_tagKeeper.getTags()) {
        std::smatch m;
        if (std::regex_match(tag, m, RE))
            return std::stoll(m[1].str());
    }
    return std::nullopt;
}

// The space whose windows are laid out: the current one, or for a full-screen
// space its home desktop (or the nearest ordinary desktop).
PHLWORKSPACE chooseTarget(const PHLMONITOR& m, const PHLWORKSPACE& origin) {
    if (!origin || !isFullscreenSpace(origin))
        return origin;
    const auto spaces = monitorSpaces(m);
    if (const auto fs = fullscreenWindowOf(origin)) {
        if (const auto home = homeTag(fs)) {
            for (const auto& ws : spaces)
                if (ws->m_id == *home && !isFullscreenSpace(ws))
                    return ws;
        }
    }
    PHLWORKSPACE best;
    for (const auto& ws : spaces) {
        if (isFullscreenSpace(ws))
            continue;
        if (!best || std::abs(ws->m_id - origin->m_id) < std::abs(best->m_id - origin->m_id) ||
            (std::abs(ws->m_id - origin->m_id) == std::abs(best->m_id - origin->m_id) && ws->m_id < best->m_id))
            best = ws;
    }
    return best ? best : origin;
}

CBox realRect(const PHLWINDOW& w, const PHLMONITOR& m) {
    const auto pos  = w->position(Desktop::View::IGeometric::GEOMETRIC_CURRENT);
    const auto size = w->size(Desktop::View::IGeometric::GEOMETRIC_CURRENT);
    return {pos.x - m->m_position.x, pos.y - m->m_position.y, std::max(size.x, 1.0), std::max(size.y, 1.0)};
}

std::string prettyName(const PHLWINDOW& w) {
    std::string name = w->m_initialClass.empty() ? w->m_class : w->m_initialClass;
    if (const auto dot = name.rfind('.'); dot != std::string::npos && dot + 1 < name.size())
        name = name.substr(dot + 1);
    if (name.empty())
        name = w->m_title;
    if (!name.empty())
        name[0] = std::toupper(static_cast<unsigned char>(name[0]));
    return name;
}

// ------------------------------------------------------------------ layout --
void layoutSpaces() {
    const auto m = mon();
    if (!m)
        return;
    const auto list = monitorSpaces(m);
    const double MW = m->m_size.x, MH = m->m_size.y;
    double       th = MH * BAR_THUMB_RATIO, tw = th * MW / MH;
    const double addW  = th * 0.55;
    const double avail = MW - 2 * (addW + 2 * BAR_GAP);
    const double n     = list.size();
    double       total = n * tw + std::max(0.0, n - 1) * BAR_GAP;
    if (total > avail && n > 0) {
        tw    = (avail - (n - 1) * BAR_GAP) / n;
        th    = tw * MH / MW;
        total = avail;
    }
    const double x0 = (MW - total) / 2;
    // indices into the bar must keep naming the same spaces
    auto refAt = [](int i) { return i >= 0 && i < sc<int>(S.spaces.size()) ? S.spaces[i].ws : PHLWORKSPACEREF{}; };
    const auto pressRef = refAt(S.pressSpace), closeRef = refAt(S.pressClose), hoverCloseRef = refAt(S.closeFor);
    std::vector<SSpace> next;
    int index = 0;
    for (const auto& ws : list) {
        SSpace s;
        s.ws  = ws;
        s.box = {x0 + index * (tw + BAR_GAP), BAR_TOP, tw, th};
        s.x   = s.box.x;
        for (const auto& old : S.spaces)
            if (old.ws.lock() == ws && S.active && S.p > 0)
                s.x = old.x;
        if (const auto fs = fullscreenWindowOf(ws))
            s.label = prettyName(fs);
        else
            s.label = std::format("Desktop {}", ws->m_id);
        next.push_back(s);
        ++index;
    }
    S.spaces   = std::move(next);
    auto indexOf = [](const PHLWORKSPACEREF& ref) {
        const auto ws = ref.lock();
        for (size_t i = 0; ws && i < S.spaces.size(); ++i)
            if (S.spaces[i].ws.lock() == ws)
                return sc<int>(i);
        return -1;
    };
    if (S.pressSpace >= 0) {
        S.pressSpace = indexOf(pressRef);
        if (S.pressSpace < 0) {
            S.spaceDragging = false;
            S.pressed       = false;
        }
    }
    if (S.pressClose >= 0)
        S.pressClose = indexOf(closeRef);
    S.closeFor   = indexOf(hoverCloseRef);
    S.hoverSpace = S.hoverClose = -1;
    S.dropIndex  = std::clamp(S.dropIndex, -1, sc<int>(S.spaces.size()) - 1);
    S.addBox   = {MW - BAR_GAP - addW, BAR_TOP, addW, th};
    S.barBottom = BAR_TOP + th + BAR_LABEL_SPACE;
}

// Rows of windows sharing one scale; window order follows their positions on screen.
std::vector<CBox> exposeLayout(const std::vector<CBox>& rects, const CBox& area) {
    const size_t n = rects.size();
    std::vector<CBox> out(n);
    if (!n)
        return out;
    std::vector<size_t> byY(n);
    for (size_t i = 0; i < n; ++i)
        byY[i] = i;
    std::ranges::stable_sort(byY, [&](size_t a, size_t b) { return rects[a].middle().y < rects[b].middle().y; });

    double                           bestScale = -1;
    std::vector<std::vector<size_t>> bestRows;
    for (size_t rows = 1; rows <= n; ++rows) {
        std::vector<std::vector<size_t>> grid(rows);
        size_t                           at = 0;
        for (size_t r = 0; r < rows; ++r) {
            const size_t count = n / rows + (r < n % rows ? 1 : 0);
            for (size_t k = 0; k < count; ++k)
                grid[r].push_back(byY[at++]);
            std::ranges::stable_sort(grid[r], [&](size_t a, size_t b) { return rects[a].middle().x < rects[b].middle().x; });
        }
        double scale = 1.0, heights = 0;
        for (const auto& row : grid) {
            double widths = 0, maxH = 0;
            for (auto i : row) {
                widths += rects[i].w;
                maxH = std::max(maxH, rects[i].h);
            }
            heights += maxH;
            scale = std::min(scale, (area.w - SLOT_GAP * (row.size() - 1)) / widths);
        }
        scale = std::min(scale, (area.h - SLOT_GAP * (rows - 1)) / heights);
        if (scale > bestScale + 1e-6) {
            bestScale = scale;
            bestRows  = grid;
        }
    }
    const double s = std::max(bestScale, 0.02);
    double       totalH = SLOT_GAP * (bestRows.size() - 1);
    for (const auto& row : bestRows) {
        double maxH = 0;
        for (auto i : row)
            maxH = std::max(maxH, rects[i].h);
        totalH += maxH * s;
    }
    double y = area.y + (area.h - totalH) / 2;
    for (const auto& row : bestRows) {
        double widths = SLOT_GAP * (row.size() - 1), maxH = 0;
        for (auto i : row) {
            widths += rects[i].w * s;
            maxH = std::max(maxH, rects[i].h * s);
        }
        double x = area.x + (area.w - widths) / 2;
        for (auto i : row) {
            out[i] = {x, y + (maxH - rects[i].h * s) / 2, rects[i].w * s, rects[i].h * s};
            x += rects[i].w * s + SLOT_GAP;
        }
        y += maxH + SLOT_GAP;
    }
    return out;
}

void layoutWindows(bool snap) {
    const auto m  = mon();
    const auto ws = S.target.lock();
    if (!m)
        return;
    const auto        list = windowsOn(ws);
    std::vector<CBox> rects;
    for (const auto& w : list)
        rects.push_back(realRect(w, m));
    const CBox area{AREA_MARGIN_X, S.barBottom + AREA_MARGIN_TOP, m->m_size.x - 2 * AREA_MARGIN_X, m->m_size.y - S.barBottom - AREA_MARGIN_TOP - AREA_MARGIN_BOT};
    const auto goals = exposeLayout(rects, area);

    std::vector<SSlot> next;
    for (size_t i = 0; i < list.size(); ++i) {
        SSlot slot{list[i], goals[i], goals[i]};
        if (!snap)
            for (const auto& old : S.slots)
                if (old.window.lock() == list[i])
                    slot.shown = old.shown;
        next.push_back(slot);
    }
    S.slots = std::move(next);
    if (S.keySel >= sc<int>(S.slots.size()))
        S.keySel = -1;
}

bool spacesStale() {
    const auto m = mon();
    if (!m)
        return false;
    const auto list = monitorSpaces(m);
    if (list.size() != S.spaces.size())
        return true;
    for (size_t i = 0; i < list.size(); ++i) {
        if (S.spaces[i].ws.lock() != list[i])
            return true;
        // labels follow ids and full-screen state
        const auto fs = fullscreenWindowOf(list[i]);
        if (S.spaces[i].label != (fs ? prettyName(fs) : std::format("Desktop {}", list[i]->m_id)))
            return true;
    }
    return false;
}

int spaceIndex(const PHLWORKSPACE& ws) {
    for (size_t i = 0; i < S.spaces.size(); ++i)
        if (S.spaces[i].ws.lock() == ws)
            return i;
    return -1;
}

// --------------------------------------------------------------- capturing --
SP<Render::IFramebuffer> prepareFB(SP<Render::IFramebuffer> fb, const PHLMONITOR& m, const char* name) {
    if (!fb)
        fb = g_pHyprRenderer->createFB(name);
    if (!fb->isAllocated() || fb->m_size != m->m_pixelSize) {
        fb->alloc(m->m_pixelSize.x, m->m_pixelSize.y, DRM_FORMAT_ABGR8888);
        fb->setImageDescription(m->workBufferImageDescription());
    }
    return fb;
}

template <typename F>
void fakeRender(const PHLMONITOR& m, const SP<Render::IFramebuffer>& fb, CRegion damage, F&& draw, bool blockFeedback = true) {
    const bool snapshot = g_pHyprRenderer->m_bRenderingSnapshot, feedback = g_pHyprRenderer->m_bBlockSurfaceFeedback;
    if (!g_pHyprRenderer->beginFullFakeRender(m, damage, fb))
        return;
    g_pHyprRenderer->m_bRenderingSnapshot    = true;
    g_pHyprRenderer->m_bBlockSurfaceFeedback = blockFeedback;
    g_pHyprRenderer->draw(CClearPassElement::SClearData{CHyprColor(0, 0, 0, 0)});
    g_pHyprRenderer->startRenderPass();
    draw();
    g_pHyprRenderer->endRender();
    g_pHyprRenderer->m_bRenderingSnapshot    = snapshot;
    g_pHyprRenderer->m_bBlockSurfaceFeedback = feedback;
}

void captureWindow(SWin& entry, const PHLMONITOR& m) {
    const auto w = entry.window.lock();
    if (!w || !w->m_isMapped || !w->wlSurface() || !w->wlSurface()->resource())
        return;
    const bool fresh     = !entry.fb || !entry.fb->isAllocated() || entry.fb->m_size != m->m_pixelSize;
    entry.fb             = prepareFB(entry.fb, m, "hyprspaces window");
    const auto size      = w->size(Desktop::View::IGeometric::GEOMETRIC_CURRENT) * m->m_scale;
    // New storage is uninitialised: clear all of it once, and again whenever
    // the window's size changes, so nothing stale shows around the content.
    CRegion damage = fresh || size != entry.size ? CRegion{0.0, 0.0, m->m_pixelSize.x, m->m_pixelSize.y} :
                                                   CRegion{0.0, 0.0, std::ceil(size.x) + 2, std::ceil(size.y) + 2};
    entry.size     = size;
    // Like screensharing: hidden windows get frame callbacks so their thumbnails stay current.
    const bool visible = g_pHyprRenderer->shouldRenderWindow(w);
    fakeRender(m, entry.fb, damage, [&] { g_pHyprRenderer->renderWindow(w, m, Time::steadyNow(), false, Render::RENDER_PASS_ALL, true, true); }, visible);
    entry.captured = clockNow();
}

void captureLayers(const PHLMONITOR& m) {
    const auto now  = Time::steadyNow();
    CRegion    full{0.0, 0.0, m->m_transformedSize.x, m->m_transformedSize.y};
    g_wallpaper     = prepareFB(g_wallpaper, m, "hyprspaces wallpaper");
    fakeRender(m, g_wallpaper, full, [&] {
        CRectPassElement::SRectData bg;
        bg.box   = {0, 0, m->m_transformedSize.x, m->m_transformedSize.y};
        bg.color = CHyprColor(0.08, 0.08, 0.1, 1);
        g_pHyprRenderer->addPassElement(makeUnique<CRectPassElement>(bg));
        for (int layer : {0, 1})
            for (const auto& ls : m->m_layerSurfaceLayers[layer])
                if (const auto l = ls.lock())
                    g_pHyprRenderer->renderLayer(l, m, now);
    });
    g_topLayers = prepareFB(g_topLayers, m, "hyprspaces top layers");
    fakeRender(m, g_topLayers, full, [&] {
        for (int layer : {2, 3})
            for (const auto& ls : m->m_layerSurfaceLayers[layer])
                if (const auto l = ls.lock())
                    g_pHyprRenderer->renderLayer(l, m, now);
    });
}

void refreshCaptures(const PHLMONITOR& m) {
    const double now      = clockNow();
    const auto   target   = S.target.lock();
    const auto   endpoint = S.endpoint.lock();
    const bool   moving   = S.tracking || S.animating;
    int          others   = 2; // stale thumbnails refreshed per frame, outside the shown space
    std::set<Desktop::View::CWindow*> alive;
    for (const auto& space : S.spaces) {
        const auto ws = space.ws.lock();
        for (const auto& w : windowsOn(ws)) {
            alive.insert(w.get());
            auto& entry = g_wins[w.get()];
            if (entry.window.lock() != w) {
                entry        = {};
                entry.window = w;
            }
            const bool big   = ws == target || ws == endpoint;
            const bool stale = entry.captured < S.openedAt;
            bool       capture;
            if (stale)
                // first frame: everything drawn large; the rest a few per frame
                capture = big || !entry.fb || others-- > 0;
            else if (moving)
                capture = false; // motion hides content changes; keep the frame budget for drawing
            else
                capture = now - entry.captured > (big ? 1.0 / 30.0 : 1.0);
            if (capture) {
                const double t0 = clockNow();
                captureWindow(entry, m);
                ++g_capturesThisFrame;
                if (g_profile)
                    g_captureMs.push_back((clockNow() - t0) * 1000);
            }
        }
    }
    std::erase_if(g_wins, [&](const auto& kv) { return !alive.contains(kv.first); });
}

// ----------------------------------------------------------------- drawing --
void addTex(const SP<Render::ITexture>& tex, const CBox& box, float alpha, const CBox& clip = {}, int round = 0) {
    if (!tex || alpha <= 0.001F)
        return;
    CTexPassElement::SRenderData data;
    data.tex     = tex;
    data.box     = box;
    data.a       = alpha;
    data.clipBox = clip;
    data.round   = round;
    g_pHyprRenderer->addPassElement(makeUnique<CTexPassElement>(std::move(data)));
}

void addRect(const CBox& box, CHyprColor color, int round = 0) {
    if (color.a <= 0.001)
        return;
    CRectPassElement::SRectData data;
    data.box   = box;
    data.color = color;
    data.round = round;
    g_pHyprRenderer->addPassElement(makeUnique<CRectPassElement>(data));
}

CBox toPx(const CBox& b, double scale) {
    return CBox{b.x * scale, b.y * scale, b.w * scale, b.h * scale}.round();
}

// Draw a captured window so that its content fills `target` (logical).
void drawWindow(const PHLWINDOW& w, const CBox& target, float alpha, const PHLMONITOR& m, std::optional<CBox> clip = std::nullopt) {
    const auto it = g_wins.find(w.get());
    if (it == g_wins.end() || !it->second.fb)
        return;
    const auto size = w->size(Desktop::View::IGeometric::GEOMETRIC_CURRENT);
    if (size.x < 1 || size.y < 1)
        return;
    const double k   = target.w / size.x;
    const double sc_ = m->m_scale;
    const CBox   texBox{target.x * sc_, target.y * sc_, m->m_transformedSize.x * k, m->m_transformedSize.y * k};
    CBox         clipBox = toPx(target, sc_);
    if (clip)
        clipBox = clipBox.intersection(toPx(*clip, sc_));
    if (clipBox.w <= 0 || clipBox.h <= 0)
        return;
    addTex(it->second.fb->getTexture(), texBox, alpha, clipBox);
}

// A whole space (wallpaper and windows) scaled into `box`.
void drawComposite(const PHLWORKSPACE& ws, const CBox& box, float alpha, const PHLMONITOR& m, int round) {
    const double k = box.w / m->m_size.x;
    if (g_wallpaper)
        addTex(g_wallpaper->getTexture(), toPx(box, m->m_scale), alpha, {}, round);
    for (const auto& w : windowsOn(ws)) {
        const auto r = realRect(w, m);
        drawWindow(w, {box.x + r.x * k, box.y + r.y * k, r.w * k, r.h * k}, alpha, m, box);
    }
}

SP<Render::ITexture> textTexture(const std::string& text, int pt, const PHLMONITOR& m) {
    const auto key = std::format("{}\x1f{}\x1f{}", text, pt, m->m_scale);
    if (auto it = S.text.find(key); it != S.text.end())
        return it->second;
    auto tex     = g_pHyprRenderer->renderText(text, CHyprColor(1, 1, 1, 1), sc<int>(pt * m->m_scale), false, "", sc<int>(420 * m->m_scale), 500);
    S.text[key] = tex;
    return tex;
}

void drawLabel(const std::string& text, double centerX, double topY, float alpha, const PHLMONITOR& m, int pt, bool pill) {
    const auto tex = textTexture(text, pt, m);
    if (!tex)
        return;
    const double sc_ = m->m_scale;
    const double w = tex->m_size.x, h = tex->m_size.y;
    CBox         box{centerX * sc_ - w / 2, topY * sc_, w, h};
    box.round();
    if (pill)
        addRect(CBox{box.x - 10 * sc_, box.y - 4 * sc_, w + 20 * sc_, h + 8 * sc_}.round(), CHyprColor(0.1, 0.1, 0.12, 0.78 * alpha), sc<int>((h + 8 * sc_) / 2));
    addTex(tex, box, alpha);
}

double barShift(double e) {
    return -(S.barBottom + 12) * (1 - e);
}

Vector2D cursorLocal();

CBox spaceBoxShown(int i, double e) {
    auto b = S.spaces[i].box;
    if (S.spaceDragging && i == S.pressSpace) {
        const auto c = cursorLocal();
        return {c.x - S.grabOffset.x, c.y - S.grabOffset.y, b.w, b.h};
    }
    b.x = S.spaces[i].x;
    b.y += barShift(e);
    return b;
}

// Where space `i` sits while another one is dragged to S.dropIndex.
double spaceGoalX(int i) {
    if (!S.spaceDragging || S.pressSpace < 0 || S.dropIndex < 0 || i == S.pressSpace)
        return S.spaces[i].box.x;
    int pos = i;
    if (i > S.pressSpace)
        --pos;
    if (pos >= S.dropIndex)
        ++pos;
    return S.spaces[std::clamp(pos, 0, sc<int>(S.spaces.size()) - 1)].box.x;
}

constexpr double CLOSE_RADIUS = 12.0;

Vector2D closeCenter(int i, double e) {
    const auto b = spaceBoxShown(i, e);
    return {b.x + 4, b.y + 4};
}

// Whether space `i` offers a close button: the last ordinary desktop stays.
bool closable(int i) {
    const auto ws = S.spaces[i].ws.lock();
    if (!ws)
        return false;
    if (isFullscreenSpace(ws))
        return true;
    int ordinary = 0;
    for (const auto& space : S.spaces)
        if (const auto other = space.ws.lock(); other && !isFullscreenSpace(other))
            ++ordinary;
    return ordinary > 1;
}

CBox slotRect(const SSlot& slot, const PHLWINDOW& w, const PHLMONITOR& m, double e, bool endpointIsTarget, float& alpha) {
    const double fade = clamp01((clockNow() - S.targetChanged) / 0.2);
    if (endpointIsTarget) {
        alpha = fade;
        return lerpBox(realRect(w, m), slot.shown, e);
    }
    alpha = e * fade;
    return scaleAround(slot.shown, 1.0 + 0.07 * (1 - e));
}

void render(const PHLMONITOR& m) {
    const double e   = S.p;
    const double sc_ = m->m_scale;
    const CBox   full{0, 0, m->m_transformedSize.x, m->m_transformedSize.y};
    const auto   target   = S.target.lock();
    const auto   endpoint = S.endpoint.lock();

    addRect(full, CHyprColor(0, 0, 0, 1));
    if (g_wallpaper)
        addTex(g_wallpaper->getTexture(), full, 1);
    addRect(full, CHyprColor(0, 0, 0, DIM_ALPHA * e));

    // spaces bar; a space being dragged is drawn last, on top
    const int lifted = S.spaceDragging ? S.pressSpace : -1;
    auto      drawSpace = [&](int i) {
        const auto ws = S.spaces[i].ws.lock();
        if (!ws)
            return;
        auto       box     = spaceBoxShown(i, e);
        const bool current = ws == target;
        const bool hovered = i == S.hoverSpace && !S.spaceDragging;
        if (i == lifted) {
            box = scaleAround(box, 1.06);
            addRect(toPx(CBox{box.x - 3, box.y - 3, box.w + 6, box.h + 6}, sc_), ACCENT.modifyA(ACCENT.a * e), sc<int>(9 * sc_));
        } else if (hovered && S.dragging)
            addRect(toPx(CBox{box.x - 4, box.y - 4, box.w + 8, box.h + 8}, sc_), ACCENT.modifyA(ACCENT.a * e), sc<int>(10 * sc_));
        else if (current || hovered)
            addRect(toPx(CBox{box.x - 3, box.y - 3, box.w + 6, box.h + 6}, sc_), CHyprColor(1, 1, 1, (current ? 0.9 : 0.45) * e), sc<int>(9 * sc_));
        drawComposite(ws, box, e, m, sc<int>(7 * sc_));
        if (i != lifted)
            drawLabel(S.spaces[i].label, box.middle().x, box.y + box.h + 8, e, m, 11, false);
    };
    for (int i = 0; i < sc<int>(S.spaces.size()); ++i)
        if (i != lifted)
            drawSpace(i);

    // close button of the hovered space
    if (S.closeFor >= 0 && S.closeFor < sc<int>(S.spaces.size()) && !S.dragging && !S.spaceDragging && !S.closeHeld && e > 0.98 && closable(S.closeFor)) {
        const auto c   = closeCenter(S.closeFor, e);
        const bool hot = S.hoverClose == S.closeFor;
        const double ring = CLOSE_RADIUS + 1.5;
        addRect(toPx(CBox{c.x - ring, c.y - ring, 2 * ring, 2 * ring}, sc_), CHyprColor(1, 1, 1, 0.55), sc<int>(ring * sc_));
        addRect(toPx(CBox{c.x - CLOSE_RADIUS, c.y - CLOSE_RADIUS, 2 * CLOSE_RADIUS, 2 * CLOSE_RADIUS}, sc_), hot ? CHyprColor(0.85, 0.25, 0.25, 1) : CHyprColor(0.2, 0.2, 0.23, 1),
                sc<int>(CLOSE_RADIUS * sc_));
        if (const auto tex = textTexture("\u2715", 11, m)) {
            CBox tb{c.x * sc_ - tex->m_size.x / 2, c.y * sc_ - tex->m_size.y / 2, tex->m_size.x, tex->m_size.y};
            addTex(tex, tb.round(), 1);
        }
    }

    // add button
    {
        auto       box = S.addBox;
        box.y += barShift(e);
        const bool hot = S.hoverAdd;
        CHyprColor fill = hot && S.dragging ? ACCENT.modifyA(0.55) : CHyprColor(1, 1, 1, hot ? 0.24 : 0.12);
        addRect(toPx(box, sc_), fill.modifyA(fill.a * e), sc<int>(9 * sc_));
        if (const auto tex = textTexture("+", 26, m)) {
            CBox tb{box.middle().x * sc_ - tex->m_size.x / 2, box.middle().y * sc_ - tex->m_size.y / 2, tex->m_size.x, tex->m_size.y};
            addTex(tex, tb.round(), e * (hot ? 1.0 : 0.8));
        }
    }

    // windows of the shown space
    const bool endpointIsTarget = !endpoint || endpoint == target;
    int        dragIndex        = S.dragging ? S.pressSlot : -1;
    for (int pass = 0; pass < 2; ++pass) {
        for (size_t i = 0; i < S.slots.size(); ++i) {
            const auto w = S.slots[i].window.lock();
            if (!w)
                continue;
            const bool hot = sc<int>(i) == S.hoverSlot || sc<int>(i) == S.keySel;
            // hovered and dragged windows go on top
            if ((pass == 0) == (hot || sc<int>(i) == dragIndex))
                continue;
            float alpha = 1;
            CBox  box   = slotRect(S.slots[i], w, m, e, endpointIsTarget, alpha);
            if (sc<int>(i) == dragIndex) {
                const auto cursor = g_pInputManager->getMouseCoordsInternal() - m->m_position;
                box               = scaleAround(box, 0.75);
                box.x += cursor.x - S.pressPos.x;
                box.y += cursor.y - S.pressPos.y;
            }
            if (hot && e > 0.5 && !S.dragging)
                addRect(toPx(CBox{box.x - 4, box.y - 4, box.w + 8, box.h + 8}, sc_), ACCENT.modifyA(ACCENT.a * alpha * e), sc<int>(10 * sc_));
            // Backing for clients whose buffer lags behind their new size.
            addRect(toPx(box, sc_), CHyprColor(0.11, 0.11, 0.13, alpha * std::max(e, 0.0)));
            drawWindow(w, box, alpha, m);
            if (hot && e > 0.98 && !S.dragging) {
                std::string title = w->m_title.empty() ? prettyName(w) : w->m_title;
                if (title.size() > 90)
                    title = title.substr(0, 87) + "...";
                drawLabel(title, box.middle().x, box.y + box.h + 12, 1, m, 11, true);
            }
        }
    }

    // zoom into / out of another space's thumbnail
    if (!endpointIsTarget && endpoint) {
        const int idx = spaceIndex(endpoint);
        CBox      from = idx >= 0 ? spaceBoxShown(idx, e) : scaleAround({0, 0, m->m_size.x, m->m_size.y}, 0.2);
        const auto box = lerpBox(from, {0, 0, m->m_size.x, m->m_size.y}, 1 - e);
        drawComposite(endpoint, box, 1, m, sc<int>(7 * sc_ * e));
    }

    if (lifted >= 0)
        drawSpace(lifted);

    if (g_topLayers && e < 1)
        addTex(g_topLayers->getTexture(), full, std::pow(1 - e, 2));
}

// ---------------------------------------------------------------- lifecycle --
void damage() {
    if (const auto m = mon()) {
        g_pHyprRenderer->damageMonitor(m);
        m->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
    }
}

void animateTo(double to) {
    S.animating = true;
    S.animFrom  = S.p;
    S.animTo    = to;
    S.animStart = clockNow();
    S.animDur   = std::max(0.12, ANIM_SECONDS * std::abs(to - S.p));
    damage();
}

void writeProfile() {
    if (!g_profile || g_frameDts.empty())
        return;
    auto sorted = g_frameDts;
    std::ranges::sort(sorted);
    double sum = 0;
    int    slow = 0;
    for (double d : g_frameDts) {
        sum += d;
        slow += d > 12.5;
    }
    double capSum = 0, capMax = 0;
    for (double c : g_captureMs) {
        capSum += c;
        capMax = std::max(capMax, c);
    }
    const char*   dir = getenv("XDG_RUNTIME_DIR");
    std::ofstream out(std::string(dir ? dir : "/tmp") + "/hyprspaces-profile.txt", std::ios::app);
    out << std::format("{} frames={} mean={:.2f}ms p50={:.2f} p95={:.2f} max={:.2f} over12.5ms={} captures={} captureMean={:.3f}ms captureMax={:.3f}ms\n",
                       (long)time(nullptr), g_frameDts.size(), sum / g_frameDts.size(), sorted[sorted.size() / 2],
                       sorted[sorted.size() * 95 / 100], sorted.back(), slow, g_captureMs.size(), g_captureMs.empty() ? 0 : capSum / g_captureMs.size(), capMax);
    g_frameDts.clear();
    g_captureMs.clear();
}

int releaseCaches(void*) {
    if (!S.active) {
        g_wins.clear();
        g_wallpaper.reset();
        g_topLayers.reset();
    }
    return 0;
}

void deactivate() {
    if (!S.active)
        return;
    trace("deactivate");
    const auto m                            = mon();
    S.active                                = false;
    g_pHyprRenderer->m_directScanoutBlocked = S.oldDSBlocked;
    S.presented.reset();
    S.slots.clear();
    S.spaces.clear();
    S.text.clear();
    if (g_releaseTimer)
        wl_event_source_timer_update(g_releaseTimer, RELEASE_MS);
    writeProfile();
    S.tracking = S.animating = S.dragging = S.spaceDragging = S.pressed = S.finishing = false;
    if (m)
        g_pHyprRenderer->damageMonitor(m);
}

int finishClose(void*) {
    if (!S.active)
        return 0;
    trace("finish");
    const auto m        = mon();
    const auto endpoint = S.endpoint.lock();
    const auto window   = S.focusOnClose.lock();
    deactivate();
    if (!m)
        return 0;
    const auto ws = window && window->m_workspace ? window->m_workspace : endpoint;
    if (ws && m->m_activeWorkspace != ws)
        (void)Config::Actions::changeWorkspace(ws);
    if (window && window->m_isMapped)
        Desktop::focusState()->fullWindowFocus(window, Desktop::FOCUS_REASON_DISPATCH_FOCUSWINDOW);
    for (const auto& space : monitorSpaces(m)) {
        space->m_renderOffset->warp();
        space->m_alpha->warp();
    }
    g_pHyprRenderer->damageMonitor(m);
    return 0;
}

void scheduleFinish() {
    if (S.finishing)
        return;
    S.finishing = true;
    g_finishAt  = clockNow();
    trace("schedule finish");
    // Leave the render pass before switching workspaces.
    wl_event_source_timer_update(g_finishTimer, 1);
}

// If the overlay stops being drawn it must not keep swallowing input.
bool overlayStalled() {
    return S.active && clockNow() - g_lastRender > 0.5;
}

int watchdog(void*) {
    if (!S.active)
        return 0;
    if (overlayStalled()) {
        trace(std::format("watchdog: no frames, p={:.2f} animating={} finishing={}", S.p, S.animating, S.finishing));
        if (S.finishing || (S.animating && S.animTo == 0))
            finishClose(nullptr);
        else
            deactivate();
        return 0;
    }
    damage();
    wl_event_source_timer_update(g_watchdogTimer, 150);
    return 0;
}

bool open() {
    if (S.active)
        return true;
    if (g_pSessionLockManager->isSessionLocked())
        return false;
    const auto m = Desktop::focusState()->monitor();
    if (!m || !m->m_activeWorkspace)
        return false;
    S             = SState{};
    S.monitor     = m;
    S.origin      = m->m_activeWorkspace;
    S.target      = chooseTarget(m, m->m_activeWorkspace);
    S.returnTo    = S.origin;
    S.endpoint    = S.origin;
    S.active      = true;
    S.needLayers  = true;
    S.lastFrame   = clockNow();
    S.openedAt    = S.lastFrame;
    g_frameDts.clear();
    g_captureMs.clear();
    S.targetChanged = 0;
    S.oldDSBlocked = g_pHyprRenderer->m_directScanoutBlocked;
    g_pHyprRenderer->m_directScanoutBlocked = true;
    layoutSpaces();
    layoutWindows(true);
    g_lastRender = clockNow();
    S.presented  = m->m_events.presented.listen([](const Time::steady_tp&) {
        if (S.active)
            damage();
    });
    wl_event_source_timer_update(g_watchdogTimer, 150);
    trace(std::format("open origin={} target={}", S.origin.lock() ? S.origin.lock()->m_id : -1, S.target.lock() ? S.target.lock()->m_id : -1));
    damage();
    return true;
}

void closeTo(const PHLWORKSPACE& ws, const PHLWINDOW& window) {
    if (!S.active)
        return;
    trace("closeTo");
    S.endpoint     = ws ? ws : S.returnTo.lock();
    S.focusOnClose = window;
    S.tracking      = false;
    S.dragging      = false;
    S.spaceDragging = false;
    S.pressed       = false;
    animateTo(0);
}

void setTarget(const PHLWORKSPACE& ws) {
    if (!ws || ws == S.target.lock())
        return;
    S.target        = ws;
    S.returnTo      = ws;
    S.endpoint      = ws;
    S.hoverSlot     = -1;
    S.keySel        = -1;
    S.targetChanged = clockNow();
    layoutWindows(true);
    damage();
}

void stepTarget(int step) {
    const int idx = spaceIndex(S.target.lock());
    if (idx < 0)
        return;
    const int next = std::clamp(idx + step, 0, sc<int>(S.spaces.size()) - 1);
    setTarget(S.spaces[next].ws.lock());
}

// ------------------------------------------------------------ space editing --
void notifyLua() {
    if (!g_luaState || g_luaOnChange == LUA_NOREF)
        return;
    lua_rawgeti(g_luaState, LUA_REGISTRYINDEX, g_luaOnChange);
    if (lua_pcall(g_luaState, 0, 0, 0) != LUA_OK) {
        Log::logger->log(Log::ERR, "hyprspaces: on_change: {}", lua_tostring(g_luaState, -1));
        lua_pop(g_luaState, 1);
    }
}

bool isKept(const PHLWORKSPACE& ws) {
    return std::ranges::find(g_kept, ws) != g_kept.end();
}

void keep(const PHLWORKSPACE& ws) {
    if (ws && !isKept(ws))
        g_kept.push_back(ws);
}

void forget(const PHLWORKSPACE& ws) {
    std::erase(g_kept, ws);
    if (ws)
        ws->setPersistent(false);
}

bool idTaken(WORKSPACEID id) {
    return !!State::workspaceState()->query().id(id).run();
}

WORKSPACEID freeTemporaryID() {
    WORKSPACEID id = 100001;
    while (idTaken(id))
        ++id;
    return id;
}

// Rewrite the `exclusive-home-<id>` tags of full-screen windows.
void retagHomes(const std::map<WORKSPACEID, WORKSPACEID>& moved) {
    for (const auto& w : Desktop::windowState()->windows()) {
        if (!w)
            continue;
        const auto home = homeTag(w);
        if (!home)
            continue;
        const auto it = moved.find(*home);
        if (it == moved.end() || it->second == *home)
            continue;
        auto& tags = w->m_ruleApplicator->m_tagKeeper;
        tags.applyTag(std::format("-exclusive-home-{}", *home));
        tags.applyTag(std::format("+exclusive-home-{}", it->second));
        w->m_ruleApplicator->propertiesChanged(Desktop::Rule::RULE_PROP_TAG);
    }
}

// Give `order[i]` the id `ids[i]`, moving through temporary ids so no two
// spaces ever share one.
void renumber(const std::vector<PHLWORKSPACE>& order, const std::vector<WORKSPACEID>& ids) {
    std::map<WORKSPACEID, WORKSPACEID> moved;
    std::vector<std::pair<PHLWORKSPACE, WORKSPACEID>> changes;
    for (size_t i = 0; i < order.size() && i < ids.size(); ++i)
        if (order[i] && order[i]->m_id != ids[i]) {
            moved[order[i]->m_id] = ids[i];
            changes.emplace_back(order[i], ids[i]);
        }
    if (changes.empty())
        return;
    for (auto& [ws, id] : changes)
        ws->changeID(freeTemporaryID());
    for (auto& [ws, id] : changes) {
        if (idTaken(id)) {
            Log::logger->log(Log::ERR, "hyprspaces: workspace id {} unexpectedly taken", id);
            continue;
        }
        ws->changeID(id);
    }
    retagHomes(moved);
}

std::vector<PHLWORKSPACE> barOrder() {
    std::vector<PHLWORKSPACE> out;
    for (const auto& space : S.spaces)
        if (const auto ws = space.ws.lock())
            out.push_back(ws);
    return out;
}

std::vector<WORKSPACEID> sortedIDs(const std::vector<PHLWORKSPACE>& list) {
    std::vector<WORKSPACEID> ids;
    for (const auto& ws : list)
        ids.push_back(ws->m_id);
    std::ranges::sort(ids);
    return ids;
}

void spacesChanged() {
    layoutSpaces();
    layoutWindows(false);
    damage();
    notifyLua();
}

// Move the space at bar position `from` to position `to`.
void reorderSpace(int from, int to) {
    auto order = barOrder();
    if (from < 0 || to < 0 || from >= sc<int>(order.size()) || to >= sc<int>(order.size()) || from == to)
        return;
    const auto ids = sortedIDs(order);
    const auto ws  = order[from];
    order.erase(order.begin() + from);
    order.insert(order.begin() + to, ws);
    renumber(order, ids);
    spacesChanged();
}

// A new empty desktop at the end of the bar, optionally receiving `window`.
PHLWORKSPACE addSpace(const PHLWINDOW& window) {
    const auto m = mon();
    if (!m)
        return nullptr;
    WORKSPACEID id = 1;
    for (const auto& ws : monitorSpaces(m))
        id = std::max(id, ws->m_id + 1);
    while (idTaken(id))
        ++id;
    const auto ws = State::workspaceState()->create(id, m->m_id);
    if (!ws)
        return nullptr;
    keep(ws);
    if (window)
        (void)Config::Actions::moveToWorkspace(ws, true, window);
    spacesChanged();
    return ws;
}

// Close the space at bar position `index`. A full-screen space leaves full
// screen; a desktop hands its windows to its neighbour and the following
// desktops move up one number.
void closeSpace(int index) {
    const auto m = mon();
    if (!m || index < 0 || index >= sc<int>(S.spaces.size()) || !closable(index))
        return;
    const auto ws = S.spaces[index].ws.lock();
    if (!ws)
        return;
    if (const auto fs = fullscreenWindowOf(ws)) {
        Fullscreen::controller()->setFullscreenMode(fs, Fullscreen::FSMODE_NONE, Fullscreen::FSMODE_NONE);
        // the app returns to an ordinary desktop; don't return to its old space
        const auto shown = S.target.lock();
        for (auto* ref : {&S.origin, &S.returnTo, &S.endpoint})
            if (ref->lock() == ws && shown && shown != ws)
                *ref = shown;
        damage();
        return;
    }

    PHLWORKSPACE neighbour;
    for (int step : {-1, 1}) {
        for (int i = index + step; i >= 0 && i < sc<int>(S.spaces.size()) && !neighbour; i += step)
            if (const auto other = S.spaces[i].ws.lock(); other && !isFullscreenSpace(other))
                neighbour = other;
        if (neighbour)
            break;
    }
    if (!neighbour)
        return;

    std::vector<PHLWINDOW> windows;
    for (const auto& w : Desktop::windowState()->windows())
        if (w && w->m_isMapped && w->m_workspace == ws)
            windows.push_back(w);
    for (const auto& w : windows)
        (void)Config::Actions::moveToWorkspace(neighbour, true, w);
    retagHomes({{ws->m_id, neighbour->m_id}});

    if (m->m_activeWorkspace == ws)
        (void)Config::Actions::changeWorkspace(neighbour);
    for (auto* ref : {&S.origin, &S.returnTo, &S.endpoint})
        if (ref->lock() == ws)
            *ref = neighbour;
    if (S.target.lock() == ws)
        setTarget(neighbour);

    auto order = barOrder();
    auto ids   = sortedIDs(order);
    std::erase(order, ws);
    ids.pop_back();
    forget(ws);
    ws->changeID(freeTemporaryID());
    renumber(order, ids);
    spacesChanged();
}

// Keep the desktops that exist now alive while empty, and create 1..n.
void applyKeep() {
    if (g_keepDone)
        return;
    const auto& monitors = State::monitorState()->monitors();
    PHLMONITOR first;
    for (const auto& m : monitors)
        if (m && m->m_enabled && !m->m_isUnsafeFallback && (!first || m->m_id < first->m_id))
            first = m;
    if (!first)
        return;
    g_keepDone = true;
    for (WORKSPACEID id = 1; id <= g_keepInitial; ++id)
        if (!idTaken(id))
            keep(State::workspaceState()->create(id, first->m_id));
    for (const auto& ref : State::workspaceState()->workspaces()) {
        const auto ws = ref.lock();
        if (ws && !ws->inert() && !ws->m_isSpecialWorkspace && ws->m_id > 0 && !isFullscreenSpace(ws))
            keep(ws);
    }
}

// ------------------------------------------------------------------- input --
Vector2D cursorLocal() {
    const auto m = mon();
    return m ? g_pInputManager->getMouseCoordsInternal() - m->m_position : Vector2D{};
}

void hitTest() {
    const auto m = mon();
    if (!m)
        return;
    const auto c = cursorLocal();
    S.hoverSlot = S.hoverSpace = S.hoverClose = -1;
    for (size_t i = 0; i < S.spaces.size(); ++i)
        if (!(S.spaceDragging && sc<int>(i) == S.pressSpace) && contains(spaceBoxShown(i, S.p), c))
            S.hoverSpace = i;
    // the close button pokes out of its thumbnail's corner
    if (S.closeFor >= 0 && S.closeFor < sc<int>(S.spaces.size()) && !S.spaceDragging && !S.closeHeld && closable(S.closeFor)) {
        const auto d = c - closeCenter(S.closeFor, S.p);
        if (std::hypot(d.x, d.y) <= CLOSE_RADIUS + 3) {
            S.hoverClose = S.closeFor;
            S.hoverSpace = S.closeFor;
        }
    }
    S.closeFor = S.hoverSpace;
    auto add   = S.addBox;
    add.y += barShift(S.p);
    S.hoverAdd = !S.spaceDragging && contains(add, c);
    for (int i = sc<int>(S.slots.size()) - 1; i >= 0; --i) {
        if (S.dragging && i == S.pressSlot)
            continue;
        if (contains(S.slots[i].shown, c)) {
            S.hoverSlot = i;
            break;
        }
    }
}

bool interactive() {
    return S.active && !S.finishing && !S.tracking && !(S.animating && S.animTo == 0) && S.p > 0.6;
}

void moveSelection(int dx, int dy) {
    if (S.slots.empty())
        return;
    int from = S.keySel >= 0 ? S.keySel : S.hoverSlot;
    if (from < 0) {
        S.keySel = 0;
        return;
    }
    const auto origin = S.slots[from].goal.middle();
    int        best   = -1;
    double     bestScore = 1e18;
    for (size_t i = 0; i < S.slots.size(); ++i) {
        if (sc<int>(i) == from)
            continue;
        const auto d     = S.slots[i].goal.middle() - origin;
        const double along = dx ? d.x * dx : d.y * dy;
        const double cross = dx ? std::abs(d.y) : std::abs(d.x);
        if (along <= 1)
            continue;
        const double score = along + cross * 2;
        if (score < bestScore) {
            bestScore = score;
            best      = i;
        }
    }
    if (best >= 0)
        S.keySel = best;
}

void onMouseMove(Event::SCallbackInfo& info) {
    if (overlayStalled())
        watchdog(nullptr);
    if (!S.active)
        return;
    info.cancelled = true;
    S.closeHeld    = false;
    if (S.pressed && !S.dragging && !S.spaceDragging) {
        const auto d = cursorLocal() - S.pressPos;
        if (std::hypot(d.x, d.y) > 8) {
            if (S.pressSlot >= 0)
                S.dragging = true;
            else if (S.pressSpace >= 0 && S.pressSpace < sc<int>(S.spaces.size())) {
                const auto box   = spaceBoxShown(S.pressSpace, S.p);
                S.grabOffset     = S.pressPos - Vector2D{box.x, box.y};
                S.spaceDragging  = true;
                S.dropIndex      = S.pressSpace;
            }
        }
    }
    hitTest();
    S.keySel = -1;
    damage();
}

void onMouseButton(const IPointer::SButtonEvent& e, Event::SCallbackInfo& info) {
    if (overlayStalled())
        watchdog(nullptr);
    if (!S.active) {
        if (S.eatButtons && e.state == WL_POINTER_BUTTON_STATE_RELEASED) {
            info.cancelled = true;
            S.eatButtons   = false;
        }
        return;
    }
    info.cancelled = true;
    S.eatButtons   = e.state == WL_POINTER_BUTTON_STATE_PRESSED;
    if (e.button != BTN_LEFT || !interactive())
        return;
    hitTest();
    if (e.state == WL_POINTER_BUTTON_STATE_PRESSED) {
        S.pressed    = true;
        S.pressPos   = cursorLocal();
        S.pressClose = S.hoverClose;
        S.pressAdd   = S.hoverAdd;
        S.pressSlot  = S.pressClose >= 0 || S.pressAdd ? -1 : S.hoverSlot;
        S.pressSpace = S.pressClose >= 0 || S.pressAdd || S.hoverSlot >= 0 ? -1 : S.hoverSpace;
        return;
    }
    if (!S.pressed)
        return;
    S.pressed = false;
    if (S.spaceDragging) {
        const int from = S.pressSpace, to = S.dropIndex;
        if (from >= 0 && from < sc<int>(S.spaces.size()))
            S.spaces[from].x = spaceBoxShown(from, S.p).x; // settle from where it was dropped
        S.spaceDragging = false;
        reorderSpace(from, to);
        hitTest();
        damage();
        return;
    }
    if (S.pressClose >= 0) {
        if (S.pressClose == S.hoverClose) {
            closeSpace(S.pressClose);
            // the next space slides under the pointer: no instant second close
            S.closeHeld = true;
        }
        hitTest();
        damage();
        return;
    }
    if (S.pressAdd) {
        if (S.hoverAdd)
            addSpace(nullptr);
        hitTest();
        damage();
        return;
    }
    if (S.dragging) {
        S.dragging = false;
        const auto window = S.pressSlot >= 0 && S.pressSlot < sc<int>(S.slots.size()) ? S.slots[S.pressSlot].window.lock() : nullptr;
        if (window && S.hoverAdd) {
            addSpace(window);
            layoutWindows(false);
        } else if (window && S.hoverSpace >= 0) {
            const auto ws = S.spaces[S.hoverSpace].ws.lock();
            if (ws && ws != window->m_workspace) {
                (void)Config::Actions::moveToWorkspace(ws, true, window);
                layoutWindows(false);
            }
        }
        hitTest();
        damage();
        return;
    }
    if (S.pressSlot >= 0 && S.pressSlot == S.hoverSlot) {
        closeTo(S.target.lock(), S.slots[S.pressSlot].window.lock());
    } else if (S.pressSpace >= 0 && S.pressSpace == S.hoverSpace) {
        closeTo(S.spaces[S.pressSpace].ws.lock(), nullptr);
    } else if (S.pressSlot < 0 && S.pressSpace < 0 && S.hoverSlot < 0 && S.hoverSpace < 0 && !S.hoverAdd) {
        closeTo(S.target.lock(), nullptr);
    }
}

void onKey(const IKeyboard::SKeyEvent& e, Event::SCallbackInfo& info) {
    if (e.state == WL_KEYBOARD_KEY_STATE_RELEASED) {
        if (S.eatenKeys.erase(e.keycode))
            info.cancelled = true;
        return;
    }
    if (overlayStalled())
        watchdog(nullptr);
    if (!S.active)
        return;
    info.cancelled = true;
    S.eatenKeys.insert(e.keycode);
    if (S.finishing)
        return;
    switch (e.keycode) {
        case KEY_ESC: closeTo(S.returnTo.lock(), nullptr); break;
        case KEY_ENTER:
        case KEY_KPENTER:
        case KEY_SPACE: {
            const int i = S.keySel >= 0 ? S.keySel : S.hoverSlot;
            closeTo(S.target.lock(), i >= 0 && i < sc<int>(S.slots.size()) ? S.slots[i].window.lock() : nullptr);
            break;
        }
        case KEY_LEFT: moveSelection(-1, 0); break;
        case KEY_RIGHT: moveSelection(1, 0); break;
        case KEY_UP: moveSelection(0, -1); break;
        case KEY_DOWN: moveSelection(0, 1); break;
        case KEY_TAB: stepTarget(1); break;
        default:
            if (e.keycode >= KEY_1 && e.keycode <= KEY_9) {
                const size_t idx = e.keycode - KEY_1;
                if (idx < S.spaces.size())
                    closeTo(S.spaces[idx].ws.lock(), nullptr);
            }
    }
    damage();
}

// --------------------------------------------------------------- gestures --
void gestureBegin(eTrackpadGestureDirection direction) {
    if (!S.active) {
        if (direction != TRACKPAD_GESTURE_DIR_UP || !open())
            return;
    } else if (S.finishing) {
        return;
    } else if (direction == TRACKPAD_GESTURE_DIR_DOWN) {
        S.endpoint     = S.returnTo;
        S.focusOnClose.reset();
    }
    S.tracking   = true;
    S.animating  = false;
    S.trackStart = S.p;
    S.trackAcc   = 0;
    S.lastDelta  = 0;
    S.dragging = S.spaceDragging = S.pressed = false;
}

void gestureUpdate(double dy) {
    if (!S.active || !S.tracking)
        return;
    S.trackAcc += dy;
    S.lastDelta = dy;
    S.p         = clamp01(S.trackStart - S.trackAcc / GESTURE_DISTANCE);
    damage();
}

void gestureEnd(bool cancelled) {
    if (!S.active || !S.tracking)
        return;
    S.tracking = false;
    double to;
    if (cancelled)
        to = S.trackStart;
    else if (S.lastDelta < -1.5)
        to = 1;
    else if (S.lastDelta > 1.5)
        to = 0;
    else if (S.trackStart < 0.5)
        to = S.p > 0.25 ? 1 : 0;
    else
        to = S.p < 0.75 ? 0 : 1;
    if (to == 0 && S.trackStart < 0.5) {
        S.endpoint = S.origin;
        S.focusOnClose.reset();
    }
    animateTo(to);
}

class CSpacesGesture final : public ITrackpadGesture {
  public:
    void begin(const STrackpadGestureBegin& e) override {
        ITrackpadGesture::begin(e);
        gestureBegin(e.direction);
    }
    void update(const STrackpadGestureUpdate& e) override {
        if (e.swipe)
            gestureUpdate(e.swipe->delta.y);
    }
    void end(const STrackpadGestureEnd& e) override {
        gestureEnd(e.swipe && e.swipe->cancelled);
    }
};

// ------------------------------------------------------------- render hooks --
void onPreRender(const PHLMONITOR& m) {
    if (!S.active || m != mon())
        return;
    if (g_pSessionLockManager->isSessionLocked()) {
        deactivate();
        return;
    }
    const double now = clockNow();
    if (g_profile && (S.tracking || S.animating))
        g_frameDts.push_back((now - S.lastFrame) * 1000);
    g_lastRender     = now;
    if (S.finishing && now - g_finishAt > 0.25) {
        trace("finish timer late; finishing from render");
        finishClose(nullptr);
        return;
    }
    const double dt  = std::clamp(now - S.lastFrame, 0.0, 0.1);
    S.lastFrame      = now;
    if (S.animating) {
        const double t = (now - S.animStart) / S.animDur;
        S.p            = lerp(S.animFrom, S.animTo, easeOut(t));
        if (t >= 1) {
            S.p         = S.animTo;
            S.animating = false;
            if (S.p <= 0)
                scheduleFinish();
        }
    }
    if (spacesStale())
        layoutSpaces();
    // Re-plan every frame: windows may still be resizing (new windows, moves).
    layoutWindows(false);
    if (!S.target.lock()) {
        closeTo(S.returnTo.lock(), nullptr);
        S.target = S.returnTo;
    }
    const double k = 1 - std::exp(-dt * 16);
    for (auto& slot : S.slots)
        slot.shown = lerpBox(slot.shown, slot.goal, k);
    if (S.spaceDragging && S.spaces.size() > 1 && S.pressSpace < sc<int>(S.spaces.size())) {
        const double pitch = S.spaces[1].box.x - S.spaces[0].box.x;
        const double x     = spaceBoxShown(S.pressSpace, S.p).x;
        S.dropIndex        = std::clamp(sc<int>(std::lround((x - S.spaces[0].box.x) / pitch)), 0, sc<int>(S.spaces.size()) - 1);
    }
    for (int i = 0; i < sc<int>(S.spaces.size()); ++i)
        S.spaces[i].x = lerp(S.spaces[i].x, spaceGoalX(i), 1 - std::exp(-dt * 18));
    if (!S.tracking && !S.animating && !S.pressed)
        hitTest();

    Render::GL::g_pHyprOpenGL->makeEGLCurrent();
    if (S.needLayers) {
        captureLayers(m);
        S.needLayers = false;
    }
    refreshCaptures(m);
}

void onStage(eRenderStage stage) {
    if (!S.active)
        return;
    const auto m = mon();
    if (!m || g_pHyprRenderer->m_renderData.pMonitor != m)
        return;
    if (stage == RENDER_LAST_MOMENT)
        render(m);
    else if (stage == RENDER_POST) {
        // The next frame is requested when this one is presented (see open()).
    }
}

void onSwipeBegin(Event::SCallbackInfo&) {
    S.swipeDecided = S.swipeOwned = false;
    S.swipeAcc                    = {};
}

void onSwipeUpdate(const IPointer::SSwipeUpdateEvent& e, Event::SCallbackInfo& info) {
    if (!S.active || S.tracking)
        return;
    if (S.swipeOwned) {
        info.cancelled = true;
        S.swipeAcc += e.delta;
        return;
    }
    if (S.swipeDecided)
        return;
    S.swipeAcc += e.delta;
    if (std::abs(S.swipeAcc.x) < 5 && std::abs(S.swipeAcc.y) < 5)
        return;
    S.swipeDecided = true;
    if (std::abs(S.swipeAcc.x) > std::abs(S.swipeAcc.y) && interactive()) {
        S.swipeOwned   = true;
        info.cancelled = true;
    }
}

void onSwipeEnd(const IPointer::SSwipeEndEvent& e, Event::SCallbackInfo& info) {
    if (!S.swipeOwned)
        return;
    S.swipeOwned   = false;
    info.cancelled = true;
    if (e.cancelled || std::abs(S.swipeAcc.x) < 50)
        return;
    static auto invert = CConfigValue<Config::INTEGER>("gestures:workspace_swipe_invert");
    const double dx    = *invert ? -S.swipeAcc.x : S.swipeAcc.x;
    stepTarget(dx > 0 ? 1 : -1);
}

// --------------------------------------------------------------------- lua --
int luaBind(lua_State* L) {
    const auto fingers = luaL_checkinteger(L, 1);
    (void)g_pTrackpadGestures->removeGesture(fingers, TRACKPAD_GESTURE_DIR_VERTICAL, 0, 1, false);
    auto result = g_pTrackpadGestures->addGesture(makeUnique<CSpacesGesture>(), fingers, TRACKPAD_GESTURE_DIR_VERTICAL, 0, 1, false);
    if (!result)
        return luaL_error(L, "%s", result.error().c_str());
    if (std::ranges::find(g_boundFingers, fingers) == g_boundFingers.end())
        g_boundFingers.push_back(fingers);
    return 0;
}

int luaToggle(lua_State*) {
    if (!S.active) {
        if (open())
            animateTo(1);
    } else if (!S.finishing)
        closeTo(S.returnTo.lock(), nullptr);
    return 0;
}

int luaProfile(lua_State* L) {
    g_profile = lua_toboolean(L, 1);
    return 0;
}

// keep_spaces(n): desktops stay while empty, and 1..n exist from the start.
int luaKeepSpaces(lua_State* L) {
    g_keepInitial = std::max<lua_Integer>(0, luaL_optinteger(L, 1, 0));
    applyKeep();
    return 0;
}

// on_change(fn): called after spaces were added, closed or reordered.
int luaOnChange(lua_State* L) {
    luaL_checktype(L, 1, LUA_TFUNCTION);
    if (g_luaState && g_luaOnChange != LUA_NOREF)
        luaL_unref(g_luaState, LUA_REGISTRYINDEX, g_luaOnChange);
    lua_pushvalue(L, 1);
    g_luaOnChange = luaL_ref(L, LUA_REGISTRYINDEX);
    g_luaState    = L;
    return 0;
}

#ifdef HYPRSPACES_TEST
int luaTest(lua_State* L) {
    const std::string op = luaL_checkstring(L, 1);
    const int a = luaL_optinteger(L, 2, 0), b = luaL_optinteger(L, 3, 0);
    if (op == "add") addSpace(nullptr);
    else if (op == "close") closeSpace(a);
    else if (op == "reorder") reorderSpace(a, b);
    else if (op == "drag") { S.pressSpace = a; S.spaceDragging = true; S.dropIndex = b; S.grabOffset = {20, 20}; }
    else if (op == "move") { Event::SCallbackInfo info; onMouseMove(info); }
    else if (op == "down" || op == "up") {
        IPointer::SButtonEvent e;
        e.button = BTN_LEFT;
        e.state  = op == "down" ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED;
        Event::SCallbackInfo info;
        onMouseButton(e, info);
    }
    else if (op == "key") { IKeyboard::SKeyEvent e; e.keycode = a; e.state = WL_KEYBOARD_KEY_STATE_PRESSED; Event::SCallbackInfo info; onKey(e, info); e.state = WL_KEYBOARD_KEY_STATE_RELEASED; onKey(e, info); }
    else if (op == "state") {
        lua_pushstring(L, std::format("active={} p={:.2f} target={} spaces={} hoverSpace={} hoverClose={} hoverAdd={} drag={} sdrag={} drop={}", S.active, S.p,
            S.target.lock() ? S.target.lock()->m_id : -1, S.spaces.size(), S.hoverSpace, S.hoverClose, S.hoverAdd, S.dragging, S.spaceDragging, S.dropIndex).c_str());
        std::string boxes;
        for (auto& sp : S.spaces) boxes += std::format(" [{:.0f}/{:.0f},{:.0f} {:.0f}x{:.0f}]", sp.x, sp.box.x, sp.box.y, sp.box.w, sp.box.h);
        const auto c = cursorLocal();
        boxes += std::format(" keepDone={} keepN={} kept={} mons=", g_keepDone, g_keepInitial, g_kept.size());
        for (const auto& mm : State::monitorState()->monitors()) boxes += std::format("{}(id{} en{} fb{}) ", mm->m_name, mm->m_id, mm->m_enabled, mm->m_isUnsafeFallback);
        boxes += std::format(" add[{:.0f},{:.0f} {:.0f}x{:.0f}] cursor={:.0f},{:.0f}", S.addBox.x, S.addBox.y, S.addBox.w, S.addBox.h, c.x, c.y);
        lua_pop(L, 1);
        lua_pushstring(L, (std::format("active={} p={:.2f} target={} spaces={} hoverSpace={} hoverClose={} hoverAdd={} drag={} sdrag={} drop={}", S.active, S.p,
            S.target.lock() ? S.target.lock()->m_id : -1, S.spaces.size(), S.hoverSpace, S.hoverClose, S.hoverAdd, S.dragging, S.spaceDragging, S.dropIndex) + boxes).c_str());
        return 1;
    }
    else if (op == "dump") {
        std::string out;
        for (const auto& ref : State::workspaceState()->workspaces())
            if (auto ws = ref.lock()) out += std::format("{}{} ", ws->m_id, isKept(ws) ? "k" : "");
        lua_pushstring(L, out.c_str());
        return 1;
    }
    return 0;
}
#endif

int luaActive(lua_State* L) {
    lua_pushboolean(L, S.active);
    return 1;
}

}

APICALL EXPORT std::string PLUGIN_API_VERSION() {
    return HYPRLAND_API_VERSION;
}

APICALL EXPORT PLUGIN_DESCRIPTION_INFO PLUGIN_INIT(HANDLE handle) {
    if (std::string(__hyprland_api_get_hash()) != __hyprland_api_get_client_hash())
        throw std::runtime_error("hyprspaces: incompatible Hyprland version");

    auto& ev = Event::bus()->m_events;
    g_listeners.push_back(ev.render.pre.listen([](PHLMONITOR m) { onPreRender(m); }));
    g_listeners.push_back(ev.render.stage.listen([](eRenderStage stage) { onStage(stage); }));
    g_listeners.push_back(ev.input.mouse.move.listen([](const Vector2D&, Event::SCallbackInfo& info) { onMouseMove(info); }));
    g_listeners.push_back(ev.input.mouse.button.listen([](const IPointer::SButtonEvent& e, Event::SCallbackInfo& info) { onMouseButton(e, info); }));
    g_listeners.push_back(ev.input.mouse.axis.listen([](const IPointer::SAxisEvent&, Event::SCallbackInfo& info) {
        if (S.active)
            info.cancelled = true;
    }));
    g_listeners.push_back(ev.input.keyboard.key.listen([](const IKeyboard::SKeyEvent& e, Event::SCallbackInfo& info) { onKey(e, info); }));
    g_listeners.push_back(ev.gesture.swipe.begin.listen([](const IPointer::SSwipeBeginEvent&, Event::SCallbackInfo& info) { onSwipeBegin(info); }));
    g_listeners.push_back(ev.gesture.swipe.update.listen([](const IPointer::SSwipeUpdateEvent& e, Event::SCallbackInfo& info) { onSwipeUpdate(e, info); }));
    g_listeners.push_back(ev.gesture.swipe.end.listen([](const IPointer::SSwipeEndEvent& e, Event::SCallbackInfo& info) { onSwipeEnd(e, info); }));
    g_listeners.push_back(ev.monitor.removed.listen([](PHLMONITOR m) {
        if (S.active && m == mon())
            deactivate();
    }));
    g_listeners.push_back(ev.config.preReload.listen([] {
        deactivate();
        // the configuration registers its callback again
        if (g_luaState && g_luaOnChange != LUA_NOREF)
            luaL_unref(g_luaState, LUA_REGISTRYINDEX, g_luaOnChange);
        g_luaState    = nullptr;
        g_luaOnChange = LUA_NOREF;
    }));
    g_listeners.push_back(ev.monitor.added.listen([](PHLMONITOR) { applyKeep(); }));

    HyprlandAPI::addLuaFunction(handle, "hyprspaces", "bind", luaBind);
    HyprlandAPI::addLuaFunction(handle, "hyprspaces", "toggle", luaToggle);
    HyprlandAPI::addLuaFunction(handle, "hyprspaces", "active", luaActive);
    HyprlandAPI::addLuaFunction(handle, "hyprspaces", "profile", luaProfile);
    HyprlandAPI::addLuaFunction(handle, "hyprspaces", "keep_spaces", luaKeepSpaces);
    HyprlandAPI::addLuaFunction(handle, "hyprspaces", "on_change", luaOnChange);
#ifdef HYPRSPACES_TEST
    HyprlandAPI::addLuaFunction(handle, "hyprspaces", "_test", luaTest);
#endif
    g_releaseTimer  = wl_event_loop_add_timer(g_pCompositor->m_wlEventLoop, releaseCaches, nullptr);
    g_finishTimer   = wl_event_loop_add_timer(g_pCompositor->m_wlEventLoop, finishClose, nullptr);
    g_watchdogTimer = wl_event_loop_add_timer(g_pCompositor->m_wlEventLoop, watchdog, nullptr);
    return {"hyprspaces", "Mission Control-style overview of spaces and windows", "khasinski", HYPRSPACES_VERSION};
}

APICALL EXPORT void PLUGIN_EXIT() {
    for (auto* timer : {&g_finishTimer, &g_watchdogTimer})
        if (*timer)
            wl_event_source_remove(std::exchange(*timer, nullptr));
    deactivate();
    if (g_releaseTimer)
        wl_event_source_remove(std::exchange(g_releaseTimer, nullptr));
    g_wins.clear();
    g_wallpaper.reset();
    g_topLayers.reset();
    for (auto fingers : g_boundFingers)
        (void)g_pTrackpadGestures->removeGesture(fingers, TRACKPAD_GESTURE_DIR_VERTICAL, 0, 1, false);
    g_listeners.clear();
    for (const auto& ws : g_kept)
        if (ws)
            ws->setPersistent(false);
    g_kept.clear();
    // dlclose may keep the library mapped; start clean if it is loaded again
    g_keepDone    = false;
    g_keepInitial = 0;
    g_luaState    = nullptr;
    g_luaOnChange = LUA_NOREF;
    g_boundFingers.clear();
}
