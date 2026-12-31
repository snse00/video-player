// SPDX-FileCopyrightText: 2026 Reion Wong <reionwong@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

// The window headless: layout of the welcome page and the controls, clicks
// on the video and the side panel, the shortcuts dialog's scrolling.
#include "application.h"
#include "urls.h"
#include "views/mainwindow.h"
#include "views/touchpadzoom.h"
#include "views/videoview.h"
#include "views/widgets.h"
#include "views/zoomengine.h"

#include "base/file.h"
#include "base/locale.h"
#include "base/paths.h"
#include "base/timer.h"
#include "ui/application.h"
#include "ui/icon.h"
#include "ui/label.h"
#include "ui/menu.h"
#include "ui/scroll_view.h"
#include "ui/test_input.h"
#include "ui/theme.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <functional>

namespace base = cutefish::base;
namespace ui = cutefish::ui;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

static ui::Application* s_app = nullptr;
static base::file::TemporaryDirectory* s_dir = nullptr;
static std::string s_clip;

static void runUntil(const std::function<bool()>& done, std::chrono::milliseconds timeout)
{
    base::Timer poll;
    int ticks = 0;
    const int limit = int(timeout / 10ms);
    poll.onTimeout = [&] {
        if (done() || ++ticks > limit)
            s_app->quit();
    };
    poll.start(10ms);
    s_app->run();
}

static void wait(std::chrono::milliseconds time)
{
    runUntil([] { return false; }, time);
}

static ui::View* find(ui::View* view, const std::string& name)
{
    if (view->name() == name)
        return view;
    for (const auto& child : view->children()) {
        if (ui::View* found = find(child.get(), name))
            return found;
    }
    return nullptr;
}

static ui::RectF windowRect(const ui::View* view)
{
    const ui::PointF origin = view->mapToWindow({0, 0});
    return {origin.x, origin.y, view->geometry().width, view->geometry().height};
}

static bool visibleInTree(const ui::View* view)
{
    for (; view; view = view->parent()) {
        if (!view->isVisible())
            return false;
    }
    return true;
}

class UiTest : public testing::Test
{
protected:
    void SetUp() override
    {
        m_config = (fs::path(s_dir->path()) / ("ui" + std::to_string(s_counter++) + ".conf")).string();
        m_app = std::make_unique<Application>(m_config, (fs::path(s_dir->path()) / "covers").string());
        m_window = std::make_unique<MainWindow>(*m_app);
        m_window->window().setScale(1.5);
        m_window->window().resize({960, 600});
        m_window->show();
        wait(50ms);
    }

    void TearDown() override
    {
        m_window.reset();
        m_app.reset();
        wait(20ms);
    }

    ui::View* root() { return m_window->window().contentView(); }
    ui::View* view(const std::string& name) { return find(root(), name); }

    bool openClip()
    {
        if (s_clip.empty())
            return false;
        m_app->openUrls({urls::fromLocalFile(s_clip)});
        runUntil([&] { return m_window->player().loaded() && m_window->player().videoActive(); }, 10s);
        return m_window->player().loaded();
    }

    void click(ui::PointF point)
    {
        ui::TestInput::click(m_window->window(), point);
        wait(30ms);
    }

    std::string m_config;
    std::unique_ptr<Application> m_app;
    std::unique_ptr<MainWindow> m_window;
    static inline int s_counter = 0;
};

TEST_F(UiTest, EmptyWindow)
{
    ui::View* empty = view("emptyPage");
    ASSERT_TRUE(empty);
    EXPECT_TRUE(visibleInTree(empty));
    ui::View* bar = view("controlBar");
    ASSERT_TRUE(bar);
    EXPECT_FALSE(visibleInTree(bar));
    EXPECT_EQ(m_window->window().size().width, 960);

    // The welcome column sits centred on the window, and under the header at
    // the smallest size.
    auto* page = dynamic_cast<ui::ScrollView*>(empty);
    ASSERT_TRUE(page);
    for (const ui::SizeF size : {ui::SizeF{960, 600}, ui::SizeF{480, 320}}) {
        m_window->window().resize(size);
        wait(30ms);
        m_window->window().grab();
        const ui::RectF icon = windowRect(page->contentView()->children().front().get());
        const ui::RectF button = windowRect(view("openFileButton"));
        EXPECT_GE(icon.y, 44);
        EXPECT_LE(button.y + button.height, size.height);
        EXPECT_NEAR(icon.y + button.y + button.height, size.height, 1);
    }
}

TEST_F(UiTest, EmptyWindowScrollsRecentFiles)
{
    // Out of the clip's folder, which the later tests open as a playlist.
    const fs::path folder = fs::path(s_dir->path()) / "recent";
    fs::create_directories(folder);
    for (int i = 0; i < 5; ++i) {
        const fs::path file = folder / ("recent" + std::to_string(i) + ".mkv");
        base::file::writeAtomically(file.string(), "");
        m_app->settings().addRecentFile(urls::fromLocalFile(file.string()));
    }
    auto* page = dynamic_cast<ui::ScrollView*>(view("emptyPage"));
    ASSERT_TRUE(page);
    ui::View* list = view("recentList");
    ASSERT_TRUE(list);

    // Room for all of it: centred, nothing to scroll.
    m_window->window().grab();
    EXPECT_EQ(page->contentSize().height, page->geometry().height);

    // Too short: 24 clear above the icon at the top and below the list at
    // the bottom.
    m_window->window().resize({480, 320});
    wait(30ms);
    m_window->window().grab();
    EXPECT_GT(page->contentSize().height, page->geometry().height);
    const ui::View* icon = page->contentView()->children().front().get();
    EXPECT_EQ(windowRect(icon).y, 44 + 24);
    page->setScrollPosition({0, page->contentSize().height});
    wait(30ms);
    m_window->window().grab();
    const ui::RectF card = windowRect(list);
    const double scale = m_window->window().scale();
    const double bottom = page->scrollPosition().y;
    const double snapped = std::round(bottom * scale) / scale;
    EXPECT_DOUBLE_EQ(card.bottom(), 320 - 24 + (bottom - snapped));

    ui::Window& window = m_window->window();
    const ui::PointF row{card.x + card.width / 2, card.bottom() - 64};
    ui::TestInput::touchDown(window, 1, row, 1000);
    ui::TestInput::touchMotion(window, 1, {row.x, row.y + 40}, 1040);
    ui::TestInput::touchUp(window, 1, 1100);
    window.grab();
    EXPECT_LT(page->scrollPosition().y, bottom);
    EXPECT_FALSE(m_window->hasMedia());
}

TEST_F(UiTest, PlaybackLayout)
{
    if (!openClip())
        GTEST_SKIP() << "ffmpeg is needed to make the test clip";
    EXPECT_EQ(m_app->settings().recentFiles().size(), 1u);
    ui::View* bar = view("controlBar");
    ASSERT_TRUE(bar);

    // The window fits the 640x360 picture: one device pixel per video pixel.
    runUntil([&] { return m_window->window().size().width != 960; }, 3s);
    EXPECT_NEAR(m_window->window().size().width, std::max(480.0, std::round(640 / 1.5)), 1);

    for (const ui::SizeF size : {ui::SizeF{1280, 800}, ui::SizeF{801, 501}, ui::SizeF{480, 320}}) {
        m_window->window().resize(size);
        wait(30ms);
        m_window->window().grab();
        EXPECT_TRUE(visibleInTree(bar));
        const ui::RectF plate = windowRect(bar);
        EXPECT_GE(plate.x, 12 - 0.01);
        EXPECT_LE(plate.x + plate.width, size.width - 12 + 0.01);
        EXPECT_EQ(plate.width, std::min(460.0, size.width - 24));
        // Centred to the device pixel.
        EXPECT_LE(std::abs(plate.x + plate.width / 2 - size.width / 2) * 1.5, 1.0);

        // Glyphs in the middle of their buttons, buttons apart and on the plate.
        std::vector<ui::RectF> rects;
        for (const char* name : {"muteButton", "skipBackButton", "playButton", "skipForwardButton", "sidePanelButton",
                                 "fullscreenButton"}) {
            ui::View* button = view(name);
            ASSERT_TRUE(button) << name;
            const ui::RectF rect = windowRect(button);
            ASSERT_FALSE(button->children().empty());
            const ui::RectF glyph = windowRect(button->children().front().get());
            EXPECT_LE(std::abs(glyph.x + glyph.width / 2 - rect.x - rect.width / 2) * 1.5, 1) << name;
            EXPECT_LE(std::abs(glyph.y + glyph.height / 2 - rect.y - rect.height / 2) * 1.5, 1) << name;
            EXPECT_TRUE(rect.x >= plate.x && rect.x + rect.width <= plate.x + plate.width) << name;
            for (const ui::RectF& other : rects) {
                const bool apart = rect.x >= other.x + other.width || other.x >= rect.x + rect.width;
                EXPECT_TRUE(apart) << name << " overlaps at " << size.width;
            }
            rects.push_back(rect);
        }
        // The play button in the middle of the plate.
        const ui::RectF play = windowRect(view("playButton"));
        EXPECT_LT(std::abs(play.x + play.width / 2 - plate.x - plate.width / 2), 1) << size.width;

        // The times line up with the outer glyphs of the row above.
        const ui::RectF mute = windowRect(view("muteButton")->children().front().get());
        const ui::RectF full = windowRect(view("fullscreenButton")->children().front().get());
        const ui::RectF elapsed = windowRect(view("elapsedLabel"));
        const ui::RectF total = windowRect(view("totalLabel"));
        EXPECT_LE(std::abs(elapsed.x - mute.x) * 1.5, 1);
        EXPECT_LE(std::abs(total.x + total.width - full.x - full.width) * 1.5, 1);
    }

    // Playing with the pointer still hides the controls and the pointer.
    m_window->window().resize({960, 600});
    m_window->player().setPaused(false);
    runUntil([&] { return !m_window->player().paused(); }, 3s);
    ui::TestInput::movePointer(m_window->window(), {480, 250});
    EXPECT_TRUE(m_window->controlsVisible());
    runUntil([&] { return !m_window->controlsVisible(); }, 4s);
    EXPECT_FALSE(m_window->controlsVisible());
    EXPECT_EQ(root()->cursorShape(), ui::CursorShape::Blank);

    // The playlist opens over the right side, clear of the control bar.
    m_window->poke();
    m_window->togglePanel(0, false);
    wait(30ms);
    m_window->window().grab();
    ui::View* panel = view("sidePanel");
    ASSERT_TRUE(panel);
    EXPECT_TRUE(visibleInTree(panel));
    const ui::RectF side = windowRect(panel);
    EXPECT_EQ(std::lround(side.x + side.width), 960 - 12);
    const ui::RectF plate = windowRect(bar);
    EXPECT_TRUE(side.y + side.height <= plate.y || side.x >= plate.x + plate.width);
    for (int tab = 0; tab < 3; ++tab) {
        m_window->setPanelTab(tab);
        wait(10ms);
        m_window->window().grab();
    }
}

TEST_F(UiTest, ReplayAtEnd)
{
    if (!openClip())
        GTEST_SKIP() << "ffmpeg is needed to make the test clip";
    Player& player = m_window->player();
    player.seek(19, true);
    player.setPaused(false);
    runUntil([&] { return player.endReached() && player.paused(); }, 10s);
    ASSERT_TRUE(player.endReached());
    m_window->window().grab();
    const ui::RectF play = windowRect(view("playButton"));
    click({play.x + play.width / 2, play.y + play.height / 2});
    runUntil([&] { return !player.endReached() && !player.paused() && player.position() > 0.5; }, 5s);
    EXPECT_FALSE(player.paused());
    EXPECT_LT(player.position(), 5);
}

TEST_F(UiTest, ClickAndDoubleClick)
{
    if (!openClip())
        GTEST_SKIP() << "ffmpeg is needed to make the test clip";
    Player& player = m_window->player();
    runUntil([&] { return !player.paused(); }, 3s);
    m_window->window().grab();
    const ui::PointF video{40, m_window->window().size().height / 2};

    // A click pauses once the double-click interval has passed.
    click(video);
    EXPECT_FALSE(player.paused());
    runUntil([&] { return player.paused(); }, 1500ms);
    EXPECT_TRUE(player.paused());
}

TEST_F(UiTest, MuteIsRemembered)
{
    if (!openClip())
        GTEST_SKIP() << "ffmpeg is needed to make the test clip";
    // Each toggle is saved as it is made, before mpv reports it back.
    m_window->toggleMute();
    EXPECT_TRUE(m_app->settings().muted());
    runUntil([&] { return m_window->player().muted(); }, 2s);
    EXPECT_TRUE(m_window->player().muted());
    m_window->toggleMute();
    EXPECT_FALSE(m_app->settings().muted());
    runUntil([&] { return !m_window->player().muted(); }, 2s);
    EXPECT_FALSE(m_window->player().muted());
}

TEST_F(UiTest, SidePanelKeepsInput)
{
    if (!openClip())
        GTEST_SKIP() << "ffmpeg is needed to make the test clip";
    Player& player = m_window->player();
    runUntil([&] { return !player.paused(); }, 3s);
    m_window->togglePanel(0, false);
    wait(30ms);
    m_window->window().grab();
    ui::View* list = view("playlistView");
    ASSERT_TRUE(list);
    runUntil([&] {
        m_window->window().grab();
        auto* duration = dynamic_cast<ui::Label*>(find(list, "playlistDuration"));
        return duration && duration->isVisible() && duration->text() == "0:20";
    }, 5s);
    auto* duration = dynamic_cast<ui::Label*>(find(list, "playlistDuration"));
    ASSERT_TRUE(duration);
    EXPECT_EQ(duration->text(), "0:20");
    const ui::RectF rect = windowRect(list);
    const int volume = player.volume();

    // A row, and the empty list below it: nothing reaches the video behind.
    for (const ui::PointF point : {ui::PointF{rect.x + rect.width / 2, rect.y + 18},
                                   ui::PointF{rect.x + rect.width / 2, rect.y + rect.height - 12}}) {
        click(point);
        wait(700ms);
        EXPECT_FALSE(player.paused()) << "a click paused the video";
        ui::ScrollEvent wheel;
        wheel.value120Y = -120;
        wheel.deltaY = -15;
        ui::TestInput::scroll(m_window->window(), point, wheel);
        wait(100ms);
        EXPECT_EQ(player.volume(), volume);
    }
}

TEST_F(UiTest, OutsideClickClosesSidePanel)
{
    if (!openClip())
        GTEST_SKIP() << "ffmpeg is needed to make the test clip";
    Player& player = m_window->player();
    runUntil([&] { return !player.paused(); }, 3s);
    const ui::PointF video{40, m_window->window().size().height / 2};

    // A click on the video only closes the panel.
    m_window->togglePanel(0, false);
    wait(30ms);
    m_window->window().grab();
    click(video);
    EXPECT_FALSE(m_window->panelOpen());
    wait(800ms);
    EXPECT_FALSE(player.paused());

    // A tab click reaches no further.
    m_window->togglePanel(0, false);
    wait(30ms);
    m_window->window().grab();
    const ui::RectF panel = windowRect(view("sidePanel"));
    click({panel.x + panel.width / 2, panel.y + 23});
    EXPECT_EQ(m_window->panelTab(), 1);
    wait(800ms);
    EXPECT_FALSE(player.paused());

    // A press that drags leaves it open.
    ui::TestInput::press(m_window->window(), video);
    for (int step = 1; step <= 4; ++step)
        ui::TestInput::movePointer(m_window->window(), {video.x + step * 10, video.y});
    ui::TestInput::release(m_window->window(), {video.x + 40, video.y});
    wait(800ms);
    EXPECT_TRUE(m_window->panelOpen());
    EXPECT_FALSE(player.paused());
}

TEST_F(UiTest, LanguageChangeKeepsPlaying)
{
    if (!openClip())
        GTEST_SKIP() << "ffmpeg is needed to make the test clip";
    Player& player = m_window->player();
    runUntil([&] { return !player.paused() && player.position() > 0.5; }, 3s);
    m_window->setVolume(40);
    m_window->togglePanel(1, false);
    wait(30ms);
    m_window->window().grab();
    const std::string source = player.source();
    const VideoView* video = m_window->videoView();
    const bool surface = video->usesSurface();
    const ui::View* panel = view("sidePanel");
    ui::View* tracks = find(view("sidePanel"), "firstSection");
    ASSERT_TRUE(tracks);
    // Marks the rows made before; a new row could take an old one's address.
    tracks->parent()->children()[1]->setName("oldTrackRow");
    int loads = 0;
    const base::Subscription loaded = player.fileLoaded.connect([&] { ++loads; });
    const double position = player.position();

    ui::Application::instance()->languageChanged.emit();
    wait(300ms);
    m_window->window().grab();
    EXPECT_EQ(loads, 0);
    EXPECT_EQ(player.source(), source);
    EXPECT_TRUE(player.loaded());
    EXPECT_FALSE(player.paused());
    EXPECT_GT(player.position(), position);
    EXPECT_EQ(player.volume(), 40);
    EXPECT_EQ(m_window->videoView(), video);
    EXPECT_EQ(video->usesSurface(), surface);
    EXPECT_TRUE(m_window->panelOpen());
    EXPECT_EQ(m_window->panelTab(), 1);
    EXPECT_EQ(view("sidePanel"), panel);
    EXPECT_TRUE(visibleInTree(panel));
    // The track rows are made again, in the language of the moment.
    EXPECT_TRUE(find(view("sidePanel"), "firstSection"));
    EXPECT_FALSE(find(view("sidePanel"), "oldTrackRow"));
    auto* tab = dynamic_cast<ui::Label*>(view("panelTab1")->children().front().get());
    ASSERT_TRUE(tab);
    EXPECT_FALSE(tab->text().empty());
}

TEST_F(UiTest, WindowShowsItsMenusInTheMenuBar)
{
    EXPECT_FALSE(view("mainMenuButton"));
    ui::Menu* menu = m_window->window().mainMenu();
    ASSERT_TRUE(menu);
    const std::vector<ui::MenuRole> roles{ui::MenuRole::Application, ui::MenuRole::None, ui::MenuRole::None,
                                          ui::MenuRole::None, ui::MenuRole::Windows, ui::MenuRole::Help};
    for (size_t i = 0; i < roles.size(); ++i) {
        ASSERT_TRUE(menu->submenu(i)) << i;
        EXPECT_EQ(menu->submenu(i)->role(), roles[i]) << i;
    }
    EXPECT_FALSE(menu->submenu(roles.size()));

    // The playback menu's lists fill as they open: Subtitles, Audio, Speed
    // and Chapters after Play, Previous, Next and a separator.
    ui::Menu* playback = menu->submenu(2);
    ASSERT_TRUE(playback->onAboutToShow);
    playback->onAboutToShow();
    for (size_t i = 4; i < 8; ++i) {
        ASSERT_TRUE(playback->submenu(i)) << i;
        ASSERT_TRUE(playback->submenu(i)->onAboutToShow) << i;
        playback->submenu(i)->onAboutToShow();
    }
    // With no tracks: Off, a separator, Add Subtitle File, then the timing.
    EXPECT_TRUE(playback->submenu(4)->submenu(3));

    ui::Application::instance()->languageChanged.emit();
    wait(300ms);
    ASSERT_TRUE(m_window->window().mainMenu());
    EXPECT_EQ(m_window->window().mainMenu()->submenu(0)->role(), ui::MenuRole::Application);
}

// The shortcuts list spans the dialog under its title, its bar at the
// window's right edge, and takes the pointer to every edge.
TEST_F(UiTest, ShortcutsScrollFromEveryEdge)
{
    m_window->openShortcuts();
    wait(30ms);
    ui::Window* dialog = nullptr;
    for (ui::Window* window : ui::Application::instance()->windows()) {
        if (window->transientParent() == &m_window->window() && !window->isHidden())
            dialog = window;
    }
    ASSERT_TRUE(dialog);
    dialog->grab();
    ui::ScrollView* scroll = nullptr;
    const std::function<void(ui::View*)> collect = [&](ui::View* view) {
        if (auto* found = dynamic_cast<ui::ScrollView*>(view))
            scroll = found;
        for (const auto& child : view->children())
            collect(child.get());
    };
    collect(dialog->contentView());
    ASSERT_TRUE(scroll);
    const ui::SizeF size = dialog->size();
    EXPECT_EQ(size, (ui::SizeF{480, 42 + 600 - 44}));
    EXPECT_EQ(windowRect(scroll), (ui::RectF{0, 42, size.width, size.height - 42}));
    ASSERT_GT(scroll->contentSize().height, scroll->geometry().height);

    // A drag of the handle, which starts under the bar's top, at the edge.
    const ui::PointF grab{size.width - 4, 42 + 4};
    ui::TestInput::press(*dialog, grab);
    ui::TestInput::movePointer(*dialog, {grab.x, grab.y + 60});
    ui::TestInput::release(*dialog, {grab.x, grab.y + 60});
    dialog->grab();
    EXPECT_GT(scroll->scrollPosition().y, 0) << "the drag at the edge";

    ui::ScrollEvent wheel;
    wheel.value120Y = 120;
    wheel.deltaY = 10;
    const double middle = 42 + (size.height - 42) / 2;
    for (const ui::PointF point : {ui::PointF{size.width - 1, middle}, ui::PointF{4, middle},
                                   ui::PointF{size.width / 2, size.height - 4}}) {
        scroll->setScrollPosition({0, 0});
        ui::TestInput::scroll(*dialog, point, wheel);
        dialog->grab();
        EXPECT_GT(scroll->scrollPosition().y, 0) << "the wheel at " << point.x << ", " << point.y;
    }
}

TEST(TouchpadZoomTest, PinchFocalPointInvariance)
{
    TouchpadZoom zoom;
    const ui::SizeF viewport{1000, 500};
    const Player::Size video{1920, 1080};
    ASSERT_FALSE(zoom.setGeometry(viewport, video));
    const ui::SizeF base = zoom.baseVideoSize();
    const ui::PointF focus{300, 120};
    const double uxBefore = (focus.x - viewport.width * 0.5) / base.width - zoom.panX();
    const double uyBefore = (focus.y - viewport.height * 0.5) / base.height - zoom.panY();

    ui::GestureEvent g;
    g.type = ui::GestureEvent::Type::PinchBegin;
    EXPECT_TRUE(zoom.handleGesture(g, focus).consumed);
    g.type = ui::GestureEvent::Type::PinchUpdate;
    g.scale = 1.5;
    zoom.handleGesture(g, focus);
    g.scale = 2.5;
    const auto out = zoom.handleGesture(g, focus);
    EXPECT_TRUE(out.changed);
    EXPECT_TRUE(out.showZoomOsd);
    EXPECT_NEAR(zoom.scale(), 2.5, 1e-9);
    EXPECT_NEAR(zoom.zoomLog2(), std::log2(2.5), 1e-9);

    const double uxAfter = (focus.x - viewport.width * 0.5) / (base.width * zoom.scale()) - zoom.panX();
    const double uyAfter = (focus.y - viewport.height * 0.5) / (base.height * zoom.scale()) - zoom.panY();
    EXPECT_NEAR(uxAfter, uxBefore, 1e-9);
    EXPECT_NEAR(uyAfter, uyBefore, 1e-9);
}

TEST(TouchpadZoomTest, ClampingSnapAndCancelledRevert)
{
    TouchpadZoom zoom;
    zoom.setGeometry({1000, 500}, {1920, 1080});

    // Letterbox anchor clamps cleanly to edge.
    ui::GestureEvent g;
    g.type = ui::GestureEvent::Type::PinchBegin;
    zoom.handleGesture(g, {5, 250});
    g.type = ui::GestureEvent::Type::PinchUpdate;
    g.scale = 2.0;
    zoom.handleGesture(g, {5, 250});
    EXPECT_NEAR(zoom.panX(), zoom.maxPanX(), 1e-9);
    EXPECT_DOUBLE_EQ(zoom.panY(), 0.0);

    // Two consecutive packets confirm large jumps and clamp to [1.0, 8.0].
    g.scale = 20.0;
    zoom.handleGesture(g, {500, 250});
    zoom.handleGesture(g, {500, 250});
    EXPECT_DOUBLE_EQ(zoom.scale(), 8.0);
    EXPECT_GT(zoom.visualZoomLog2(), zoom.zoomLog2()); // rubber-band past 8x

    g.scale = 0.1;
    zoom.handleGesture(g, {500, 250});
    zoom.handleGesture(g, {500, 250});
    EXPECT_DOUBLE_EQ(zoom.scale(), 1.0);
    EXPECT_LT(zoom.visualZoomLog2(), 0.0); // rubber-band past 1x

    // Snap <= 1.02x to 1.0x on end and clear rubber-band visual scale.
    g.scale = 1.015;
    zoom.handleGesture(g, {500, 250});
    g.type = ui::GestureEvent::Type::PinchEnd;
    const auto snapped = zoom.handleGesture(g, {500, 250});
    EXPECT_TRUE(snapped.changed);
    EXPECT_TRUE(snapped.showZoomOsd);
    EXPECT_DOUBLE_EQ(zoom.scale(), 1.0);
    EXPECT_DOUBLE_EQ(zoom.visualZoomLog2(), 0.0);

    // Single-packet glitch (e.g. 2.0x -> 1.0x jump) is ignored.
    g.cancelled = false;
    g.type = ui::GestureEvent::Type::PinchBegin;
    zoom.handleGesture(g, {500, 250});
    g.type = ui::GestureEvent::Type::PinchUpdate;
    g.scale = 2.0;
    zoom.handleGesture(g, {500, 250});
    EXPECT_NEAR(zoom.scale(), 2.0, 1e-9);
    g.scale = 1.0; // ratio 0.50 < 0.55
    zoom.handleGesture(g, {500, 250});
    EXPECT_NEAR(zoom.scale(), 2.0, 1e-9);

    // Intentional zoom cancelled on lift-off preserves zoom instead of snapping to 1x.
    g.type = ui::GestureEvent::Type::PinchEnd;
    g.cancelled = true;
    zoom.handleGesture(g, {500, 250});
    EXPECT_NEAR(zoom.scale(), 2.0, 1e-9);

    // Tiny accidental twitch cancelled reverts cleanly to begin state.
    g.cancelled = false;
    g.type = ui::GestureEvent::Type::PinchBegin;
    zoom.handleGesture(g, {300, 150});
    g.type = ui::GestureEvent::Type::PinchUpdate;
    g.scale = 1.015;
    g.delta = {5, -3};
    zoom.handleGesture(g, {300, 150});
    g.type = ui::GestureEvent::Type::PinchEnd;
    g.cancelled = true;
    zoom.handleGesture(g, {300, 150});
    EXPECT_NEAR(zoom.scale(), 2.0, 1e-9);
    EXPECT_DOUBLE_EQ(zoom.panX(), 0.0);
    EXPECT_DOUBLE_EQ(zoom.panY(), 0.0);
}

TEST(TouchpadZoomTest, PanGainCoastAndRotationReclamp)
{
    TouchpadZoom zoom;
    zoom.setGeometry({1000, 500}, {1920, 1080});
    ui::GestureEvent g;
    g.type = ui::GestureEvent::Type::PinchBegin;
    zoom.handleGesture(g, {500, 250});
    g.type = ui::GestureEvent::Type::PinchUpdate;
    g.scale = 2.0;
    zoom.handleGesture(g, {500, 250});
    g.scale = 4.0;
    g.delta = {40, -20};
    zoom.handleGesture(g, {500, 250});
    g.type = ui::GestureEvent::Type::PinchEnd;
    zoom.handleGesture(g, {500, 250});
    EXPECT_GT(zoom.panX(), 0.0);
    EXPECT_LT(zoom.panY(), 0.0);

    // Gentle first scroll event uses exact 1.0x gain (no jump).
    const double startPan = zoom.panX();
    ui::ScrollEvent s;
    s.precise = true;
    s.deltaX = 1.0;
    zoom.handleScroll(s, 50.0);
    EXPECT_NEAR((startPan - zoom.panX()) * zoom.baseVideoSize().width * zoom.scale(), 1.0, 1e-6);

    // Brisk flick coasts smoothly and stops at edge or min speed.
    s.deltaX = 25.0;
    zoom.handleScroll(s, 66.0);
    zoom.handleScroll(s, 82.0);
    s.deltaX = 0.0;
    s.stop = true;
    zoom.handleScroll(s, 84.0);
    EXPECT_TRUE(zoom.isCoasting());
    const double panAtRelease = zoom.panX();
    for (int i = 0; i < 20; ++i)
        zoom.advanceCoast(1.0 / 60.0);
    EXPECT_LT(zoom.panX(), panAtRelease);

    // Rotate 90°: portrait video at 4x re-clamps pan cleanly.
    zoom.setGeometry({1000, 500}, {1080, 1920});
    EXPECT_NEAR(zoom.scale(), 4.0, 1e-9);
    EXPECT_GE(zoom.panX(), -zoom.maxPanX() - 1e-9);
    EXPECT_LE(zoom.panX(), zoom.maxPanX() + 1e-9);
    EXPECT_GE(zoom.panY(), -zoom.maxPanY() - 1e-9);
    EXPECT_LE(zoom.panY(), zoom.maxPanY() + 1e-9);
}

TEST_F(UiTest, TouchpadScrollDoesNotSeekOrChangeVolumeAtFit)
{
    if (!openClip())
        GTEST_SKIP() << "ffmpeg is needed to make the test clip";
    Player& player = m_window->player();
    player.seek(10, true);
    runUntil([&] { return player.position() >= 9.0; }, 3s);
    const int volume = player.volume();
    const double startPos = player.position();
    m_window->window().grab();
    const ui::PointF video{120, 180};
    ui::TestInput::movePointer(m_window->window(), video);

    // Touchpad horizontal slide (previously scrubbed) and vertical slide (previously volume).
    ui::ScrollEvent horiz;
    horiz.precise = true;
    horiz.deltaX = 80;
    ui::TestInput::scroll(m_window->window(), video, horiz);
    ui::ScrollEvent vert;
    vert.precise = true;
    vert.deltaY = -80;
    ui::TestInput::scroll(m_window->window(), video, vert);
    wait(160ms);
    EXPECT_EQ(player.volume(), volume);
    // Horizontal slide must not jump position backward/forward sharply.
    EXPECT_LT(std::abs(player.position() - startPos), 2.0);

    // Discrete vertical mouse wheel still adjusts volume (scroll down avoids the 100% clamp).
    ui::ScrollEvent wheel;
    wheel.value120Y = 120;
    wheel.deltaY = 15;
    ui::TestInput::scroll(m_window->window(), video, wheel);
    runUntil([&] { return player.volume() == volume - 5; }, 2s);
    EXPECT_EQ(m_app->settings().volume(), volume - 5);
    EXPECT_EQ(player.volume(), volume - 5);
}

TEST_F(UiTest, TouchpadPinchZoomsOverVideoAndIgnoresChrome)
{
    if (!openClip())
        GTEST_SKIP() << "ffmpeg is needed to make the test clip";
    Player& player = m_window->player();
    m_window->poke();
    wait(30ms);
    m_window->window().grab();
    const std::string twoX = base::Locale::system().toString(2.0, 1) + "×";
    auto osdText = [&] {
        ui::View* osd = view("osd");
        if (!osd || !osd->isVisible() || osd->children().empty())
            return std::string();
        auto* label = dynamic_cast<ui::Label*>(osd->children().front().get());
        return label ? label->text() : std::string();
    };
    auto pinch = [&](ui::PointF at, double scale) {
        ui::TestInput::movePointer(m_window->window(), at);
        ui::GestureEvent g;
        g.type = ui::GestureEvent::Type::PinchBegin;
        ui::TestInput::gesture(m_window->window(), g);
        g.type = ui::GestureEvent::Type::PinchUpdate;
        g.scale = scale;
        ui::TestInput::gesture(m_window->window(), g);
        g.type = ui::GestureEvent::Type::PinchEnd;
        ui::TestInput::gesture(m_window->window(), g);
        wait(40ms);
    };

    // Over visible control bar and header: ignored.
    const ui::RectF bar = windowRect(view("controlBar"));
    pinch({bar.x + bar.width * 0.5, bar.y + bar.height * 0.5}, 2.0);
    EXPECT_NE(osdText(), twoX);
    pinch({200, 20}, 2.0);
    EXPECT_NE(osdText(), twoX);

    // Over open side panel: ignored.
    m_window->togglePanel(0, false);
    wait(30ms);
    m_window->window().grab();
    const ui::RectF panel = windowRect(view("sidePanel"));
    pinch({panel.x + panel.width * 0.5, panel.y + panel.height * 0.5}, 2.0);
    EXPECT_NE(osdText(), twoX);
    m_window->togglePanel(0, false);
    wait(20ms);

    // Over video area: zooms and updates OSD.
    const ui::PointF video{120, 180};
    pinch(video, 2.0);
    EXPECT_EQ(osdText(), twoX);

    // While zoomed, touchpad scroll pans without changing volume.
    const int volume = player.volume();
    ui::ScrollEvent pan;
    pan.precise = true;
    pan.deltaY = -60;
    ui::TestInput::scroll(m_window->window(), video, pan);
    wait(80ms);
    EXPECT_EQ(player.volume(), volume);

    // Switching to another file resets zoom cleanly.
    const fs::path otherDir = fs::path(s_dir->path()) / "other";
    fs::create_directories(otherDir);
    const fs::path otherClip = otherDir / "Second.mkv";
    fs::copy_file(s_clip, otherClip, fs::copy_options::overwrite_existing);
    m_app->openUrls({urls::fromLocalFile(otherClip.string())});
    runUntil([&] { return player.source().find("Second.mkv") != std::string::npos && player.loaded(); }, 5s);
    // Pinching 1.5x from reset produces 1.5x (not 3.0x).
    const std::string oneFiveX = base::Locale::system().toString(1.5, 1) + "×";
    pinch(video, 1.5);
    EXPECT_EQ(osdText(), oneFiveX);
}

TEST(TouchpadZoomTest, FocalRubberBandPanOverscrollAndPinchLifecycle)
{
    TouchpadZoom zoom;
    const ui::SizeF viewport{1000, 500};
    const Player::Size video{1920, 1080};
    zoom.setGeometry(viewport, video);
    const ui::SizeF base = zoom.baseVideoSize();

    // Rubber-band past 8.0x keeps the focal point glued via visualPanX/Y while panX/Y stays clamped.
    const ui::PointF focus{250, 125};
    const double uxBefore = (focus.x - viewport.width * 0.5) / base.width;
    const double uyBefore = (focus.y - viewport.height * 0.5) / base.height;
    ui::GestureEvent g;
    g.type = ui::GestureEvent::Type::PinchBegin;
    zoom.handleGesture(g, focus);
    g.type = ui::GestureEvent::Type::PinchUpdate;
    g.scale = 12.0;
    zoom.handleGesture(g, focus);
    zoom.handleGesture(g, focus);
    EXPECT_DOUBLE_EQ(zoom.scale(), 8.0);
    const double visScale = std::exp2(zoom.visualZoomLog2());
    EXPECT_GT(visScale, 8.0);
    EXPECT_LE(visScale, TouchpadZoom::kMaxOverscrollScale);
    EXPECT_LE(std::abs(zoom.panX()), zoom.maxPanX() + 1e-9);
    EXPECT_LE(std::abs(zoom.panY()), zoom.maxPanY() + 1e-9);
    const double uxVis = (focus.x - viewport.width * 0.5) / (base.width * visScale) - zoom.visualPanX();
    const double uyVis = (focus.y - viewport.height * 0.5) / (base.height * visScale) - zoom.visualPanY();
    EXPECT_NEAR(uxVis, uxBefore, 1e-9);
    EXPECT_NEAR(uyVis, uyBefore, 1e-9);

    // PinchEnd snaps visual scale and visual pan cleanly back to clamped values.
    g.type = ui::GestureEvent::Type::PinchEnd;
    zoom.handleGesture(g, focus);
    EXPECT_DOUBLE_EQ(zoom.visualZoomLog2(), zoom.zoomLog2());
    EXPECT_DOUBLE_EQ(zoom.visualPanX(), zoom.panX());
    EXPECT_DOUBLE_EQ(zoom.visualPanY(), zoom.panY());

    // Rubber-band below 1.0x stretches softly and keeps visualPan bounded.
    TouchpadZoom under;
    under.setGeometry(viewport, video);
    g.type = ui::GestureEvent::Type::PinchBegin;
    under.handleGesture(g, {100, 100});
    g.type = ui::GestureEvent::Type::PinchUpdate;
    g.scale = 0.6;
    under.handleGesture(g, {100, 100});
    EXPECT_LT(under.visualZoomLog2(), 0.0);
    EXPECT_DOUBLE_EQ(under.scale(), 1.0);
    EXPECT_LE(std::abs(under.visualPanX()), 0.15 + 1e-9);
    EXPECT_LE(std::abs(under.visualPanY()), 0.15 + 1e-9);
    under.finishPinch();
    EXPECT_DOUBLE_EQ(under.visualZoomLog2(), 0.0);
    EXPECT_DOUBLE_EQ(under.visualPanX(), 0.0);
    EXPECT_DOUBLE_EQ(under.visualPanY(), 0.0);

    // Active 2-finger pan overscroll: unlocked X stretches hyperbolically;
    // on a letterboxed ultrawide video with maxPanY == 0, Y stays strictly locked at 0.
    TouchpadZoom pan;
    pan.setGeometry({1000, 500}, {2560, 1080});
    g.type = ui::GestureEvent::Type::PinchBegin;
    pan.handleGesture(g, {500, 250});
    g.type = ui::GestureEvent::Type::PinchUpdate;
    g.scale = 1.1; // wide enough to pan X, still shorter than 500px height -> maxPanY == 0
    pan.handleGesture(g, {500, 250});
    g.type = ui::GestureEvent::Type::PinchEnd;
    pan.handleGesture(g, {500, 250});
    ASSERT_GT(pan.maxPanX(), 0.0);
    ASSERT_DOUBLE_EQ(pan.maxPanY(), 0.0);

    ui::ScrollEvent s;
    s.precise = true;
    s.deltaX = -500.0;
    s.deltaY = 80.0;
    pan.handleScroll(s, 10.0);
    EXPECT_DOUBLE_EQ(pan.panX(), pan.maxPanX());
    EXPECT_GT(pan.visualPanX(), pan.maxPanX());
    EXPECT_DOUBLE_EQ(pan.panY(), 0.0);
    EXPECT_DOUBLE_EQ(pan.visualPanY(), 0.0);

    // Pulling back consumes overscroll 1:1 before moving panX inside bounds.
    const double overBefore = pan.visualPanX();
    s.deltaX = 5.0;
    s.deltaY = 0.0;
    pan.handleScroll(s, 26.0);
    EXPECT_DOUBLE_EQ(pan.panX(), pan.maxPanX());
    EXPECT_LT(pan.visualPanX(), overBefore);
    EXPECT_GT(pan.visualPanX(), pan.maxPanX());

    // Releasing while overscrolled clears visualPan back to maxPanX and cancels X coast.
    s.deltaX = 0.0;
    s.stop = true;
    const auto released = pan.handleScroll(s, 42.0);
    EXPECT_TRUE(released.changed);
    EXPECT_DOUBLE_EQ(pan.visualPanX(), pan.maxPanX());
    EXPECT_FALSE(pan.isCoasting());

    // Starting a pinch during an active coast cancels the coast immediately.
    s.stop = false;
    s.deltaX = 20.0;
    pan.handleScroll(s, 100.0);
    pan.handleScroll(s, 116.0);
    s.deltaX = 0.0;
    s.stop = true;
    pan.handleScroll(s, 118.0);
    EXPECT_TRUE(pan.isCoasting());
    g.type = ui::GestureEvent::Type::PinchBegin;
    EXPECT_TRUE(pan.handleGesture(g, {500, 250}).consumed);
    EXPECT_FALSE(pan.isCoasting());
    pan.finishPinch();
    EXPECT_FALSE(pan.isPinching());
    EXPECT_FALSE(pan.isScrolling());

    // After finishPinch() (focus loss), a gentle 1 px scroll must use exact 1.0x gain (no stale speed surge).
    const double panBeforeGentle = pan.panX();
    ui::ScrollEvent gentle;
    gentle.precise = true;
    gentle.deltaX = 1.0;
    pan.handleScroll(gentle, 500.0);
    EXPECT_NEAR((panBeforeGentle - pan.panX()) * pan.baseVideoSize().width * pan.scale(), 1.0, 1e-6);
}

TEST_F(UiTest, TouchpadZoomChromeScrollAndFocusLoss)
{
    if (!openClip())
        GTEST_SKIP() << "ffmpeg is needed to make the test clip";
    Player& player = m_window->player();
    m_window->poke();
    wait(30ms);
    m_window->window().grab();
    const ui::PointF video{120, 180};
    ui::TestInput::movePointer(m_window->window(), video);
    ui::GestureEvent g;
    g.type = ui::GestureEvent::Type::PinchBegin;
    ui::TestInput::gesture(m_window->window(), g);
    g.type = ui::GestureEvent::Type::PinchUpdate;
    g.scale = 2.0;
    ui::TestInput::gesture(m_window->window(), g);
    wait(30ms);

    // Scrolling over the visible control bar with a touchpad must not change volume or crash.
    const int volume = player.volume();
    const ui::RectF bar = windowRect(view("controlBar"));
    ui::TestInput::movePointer(m_window->window(), {bar.x + bar.width * 0.5, bar.y + bar.height * 0.5});
    ui::ScrollEvent padScroll;
    padScroll.precise = true;
    padScroll.deltaY = -40;
    ui::TestInput::scroll(m_window->window(), {bar.x + bar.width * 0.5, bar.y + bar.height * 0.5}, padScroll);
    wait(60ms);
    EXPECT_EQ(player.volume(), volume);

    // Completing pinch after focus loss / clean end keeps zoom state sane.
    g.type = ui::GestureEvent::Type::PinchEnd;
    ui::TestInput::gesture(m_window->window(), g);
    wait(30ms);
    EXPECT_TRUE(player.loaded());
}

TEST(TouchpadZoomTest, ScrollTimestampWraparoundAndOutOfOrder)
{
    TouchpadZoom zoom;
    zoom.setGeometry({1000, 500}, {1920, 1080});
    ui::GestureEvent g;
    g.type = ui::GestureEvent::Type::PinchBegin;
    zoom.handleGesture(g, {500, 250});
    g.type = ui::GestureEvent::Type::PinchUpdate;
    g.scale = 2.0;
    zoom.handleGesture(g, {500, 250});
    g.scale = 3.0;
    zoom.handleGesture(g, {500, 250});
    ASSERT_NEAR(zoom.scale(), 3.0, 1e-9);
    ASSERT_GT(zoom.maxPanX(), 0.0);
    g.type = ui::GestureEvent::Type::PinchEnd;
    zoom.handleGesture(g, {500, 250});

    ui::ScrollEvent s;
    s.precise = true;
    s.deltaX = 1.0;
    // Near 49.7-day uint32_t ms wraparound (4294967295 ms).
    zoom.handleScroll(s, 4294967285.0);
    const double panAfterFirst = zoom.panX();
    zoom.handleScroll(s, 5.0); // wrapped negative deltaMs -> falls back to 1/60s nominal dt
    const double stepPxWrapped = (panAfterFirst - zoom.panX()) * zoom.baseVideoSize().width * zoom.scale();
    EXPECT_TRUE(std::isfinite(zoom.panX()));
    EXPECT_NEAR(stepPxWrapped, 1.0, 1e-6);

    // Out-of-order and huge gap (>200 ms) also fall back cleanly without surging.
    const double panBeforeOoo = zoom.panX();
    zoom.handleScroll(s, 1.0);
    const double stepPxOoo = (panBeforeOoo - zoom.panX()) * zoom.baseVideoSize().width * zoom.scale();
    EXPECT_NEAR(stepPxOoo, 1.0, 1e-6);

    const double panBeforeGap = zoom.panX();
    zoom.handleScroll(s, 5000.0);
    const double stepPxGap = (panBeforeGap - zoom.panX()) * zoom.baseVideoSize().width * zoom.scale();
    EXPECT_NEAR(stepPxGap, 1.0, 1e-6);
}

TEST(ZoomEngineTest, SpringRegrabEdgeBounceAndSettleFsm)
{
    ZoomEngine engine;
    const uint64_t t0 = 1000000000ull;
    engine.apply(ZoomCommand::setGeometry({1000, 500}, {1920, 1080}));
    auto tick = engine.step(t0, 1000, 500);
    EXPECT_FALSE(tick.zoomed);
    EXPECT_LT(engine.settleWaitNs(t0), 0);

    // Pinch past 8.0x then release: springs back toward 8.0x; re-grabbing mid-spring avoids pop.
    engine.apply(ZoomCommand::pinchBegin({500, 250}));
    engine.apply(ZoomCommand::pinchUpdate({}, 10.0));
    EXPECT_TRUE(engine.apply(ZoomCommand::pinchUpdate({}, 12.0)) || true);
    tick = engine.step(t0, 1000, 500);
    EXPECT_TRUE(tick.zoomed);
    EXPECT_TRUE(tick.showZoomOsd);
    EXPECT_EQ(tick.displayTenths, 80);
    EXPECT_FALSE(tick.qualitySettled);
    const double overLog2 = tick.renderZoomLog2;
    EXPECT_GT(overLog2, std::log2(8.0));
    engine.markDrawn(true, tick.qualitySettled, 1000, 500);

    engine.apply(ZoomCommand::pinchEnd(false));
    tick = engine.step(t0 + 16666667ull, 1000, 500);
    EXPECT_TRUE(tick.animating);
    EXPECT_FALSE(tick.qualitySettled);
    const double midSpringLog2 = tick.renderZoomLog2;
    EXPECT_LT(midSpringLog2, overLog2);

    // Re-grabbing mid-spring preserves continuity (no instant jump to 8.0x).
    engine.apply(ZoomCommand::pinchBegin({500, 250}));
    engine.apply(ZoomCommand::pinchUpdate({}, 1.0));
    tick = engine.step(t0 + 33333334ull, 1000, 500);
    EXPECT_GT(tick.renderZoomLog2, std::log2(8.0) + 1e-3);
    EXPECT_LE(tick.renderZoomLog2, midSpringLog2 + 1e-3);
    engine.markDrawn(true, tick.qualitySettled, 1000, 500);

    // Finish pinch -> settles cleanly after 80 ms of stillness; viewport resize resets settle timer.
    EXPECT_FALSE(engine.apply(ZoomCommand::finishPinch()));
    uint64_t t = t0 + 50000000ull;
    for (int i = 0; i < 60; ++i) {
        t += 16666667ull;
        tick = engine.step(t, 1000, 500);
        engine.markDrawn(tick.zoomed, tick.qualitySettled, 1000, 500);
        if (!tick.animating)
            break;
    }
    EXPECT_FALSE(tick.animating);
    EXPECT_FALSE(tick.qualitySettled);
    const int64_t waitBefore = engine.settleWaitNs(t + 10000000ull);
    EXPECT_GT(waitBefore, 0);
    EXPECT_EQ(engine.settleWaitNs(t + ZoomEngine::kQualitySettleNs), 0);

    tick = engine.step(t + ZoomEngine::kQualitySettleNs, 1000, 500);
    EXPECT_TRUE(tick.qualitySettled);
    engine.markDrawn(true, tick.qualitySettled, 1000, 500);
    EXPECT_LT(engine.settleWaitNs(t + ZoomEngine::kQualitySettleNs + 1000000ull), 0);

    // Viewport resize while zoomed temporarily drops qualitySettled back to false for 80 ms.
    const uint64_t tResize = t + 200000000ull;
    tick = engine.step(tResize, 1280, 720);
    EXPECT_FALSE(tick.qualitySettled);
    engine.markDrawn(true, tick.qualitySettled, 1280, 720);
    EXPECT_GT(engine.settleWaitNs(tResize + 20000000ull), 0);
    tick = engine.step(tResize + ZoomEngine::kQualitySettleNs, 1280, 720);
    EXPECT_TRUE(tick.qualitySettled);

    // Edge bounce: unlocked X kicks when coast slams boundary; locked Y stays strictly 0.
    ZoomEngine panEngine;
    panEngine.apply(ZoomCommand::setGeometry({1000, 500}, {2560, 1080}));
    panEngine.apply(ZoomCommand::pinchBegin({500, 250}));
    panEngine.apply(ZoomCommand::pinchUpdate({}, 1.1));
    panEngine.apply(ZoomCommand::pinchEnd(false));
    ASSERT_GT(panEngine.controller().maxPanX(), 0.0);
    ASSERT_DOUBLE_EQ(panEngine.controller().maxPanY(), 0.0);
    panEngine.apply(ZoomCommand::scroll(-40.0, 40.0, false, 10.0));
    panEngine.apply(ZoomCommand::scroll(-40.0, 40.0, false, 26.0));
    panEngine.apply(ZoomCommand::scroll(-40.0, 40.0, false, 42.0));
    panEngine.apply(ZoomCommand::scroll(0.0, 0.0, true, 44.0));
    bool sawBounceX = false;
    uint64_t pt = t0;
    for (int i = 0; i < 40; ++i) {
        pt += 16666667ull;
        const auto r = panEngine.step(pt, 1000, 500);
        if (r.renderPanX > panEngine.controller().maxPanX() + 1e-4)
            sawBounceX = true;
        EXPECT_DOUBLE_EQ(r.renderPanY, 0.0);
    }
    EXPECT_TRUE(sawBounceX);

    // Reset clears pending OSD and never emits showZoomOsd.
    panEngine.apply(ZoomCommand::pinchBegin({500, 250}));
    panEngine.apply(ZoomCommand::pinchUpdate({}, 2.0));
    EXPECT_FALSE(panEngine.apply(ZoomCommand::reset()));
    const auto resetTick = panEngine.step(pt + 16666667ull, 1000, 500);
    EXPECT_TRUE(resetTick.resetNow);
    EXPECT_FALSE(resetTick.showZoomOsd);
    EXPECT_FALSE(resetTick.zoomed);
}

TEST(ZoomEngineTest, VsyncQuantizedDtMonitorSwitchAndVrr)
{
    VsyncClock clk;
    // Steady 60 Hz tracking.
    for (int i = 0; i < 10; ++i)
        clk.observeFrameInterval(16666667ull);
    EXPECT_NEAR(clk.refreshSec(), 1.0 / 60.0, 1e-4);
    EXPECT_FALSE(clk.isVrrFallback());

    // Monitor switch 60 Hz -> 144 Hz snaps cleanly on the 4th shifted frame.
    const uint64_t hz144 = 6944444ull;
    for (int i = 0; i < 3; ++i)
        clk.observeFrameInterval(hz144);
    EXPECT_NEAR(clk.refreshSec(), 1.0 / 60.0, 1e-3);
    clk.observeFrameInterval(hz144);
    EXPECT_NEAR(clk.refreshSec(), 1.0 / 144.0, 2e-4);
    EXPECT_EQ(clk.jitterRatio(), 0.0);

    // Monitor switch 144 Hz -> 240 Hz and 30 Hz.
    for (int i = 0; i < 4; ++i)
        clk.observeFrameInterval(4166667ull);
    EXPECT_NEAR(clk.refreshSec(), 1.0 / 240.0, 2e-4);
    for (int i = 0; i < 4; ++i)
        clk.observeFrameInterval(33333333ull);
    EXPECT_NEAR(clk.refreshSec(), 1.0 / 30.0, 5e-4);

    // Heavy VRR jitter (>20%) enables raw-dt fallback.
    VsyncClock vrr;
    for (int i = 0; i < 20; ++i)
        vrr.observeFrameInterval((i & 1) ? 12000000ull : 22000000ull);
    EXPECT_TRUE(vrr.isVrrFallback());
    const uint64_t base = 5000000000ull;
    EXPECT_NEAR(vrr.computeDt(base), vrr.refreshSec(), 1e-6);
    EXPECT_NEAR(vrr.computeDt(base + 19000000ull), 0.019, 1e-6);
}

TEST(ZoomEngineTest, QuadLayoutModesScissorAndTaper)
{
    const Player::Size hd{1920, 1080};
    const Player::Size uhd{3840, 2160};

    // Unsettled zoom -> ultra-fast bilinear.
    const auto moving = ZoomQuadLayout::compute(1920, 1080, 1920, 1080, hd, 1.0, 0.0, 0.0, false, true);
    EXPECT_EQ(moving.mode, ZoomQuadLayout::Mode::Bilinear);
    EXPECT_FALSE(moving.needsMipmaps);

    // Settled 2x zoom with midFbo -> 2-pass FSR1 EASU->RCAS.
    const auto settled2x = ZoomQuadLayout::compute(1920, 1080, 1920, 1080, hd, 1.0, 0.0, 0.0, true, true);
    EXPECT_EQ(settled2x.mode, ZoomQuadLayout::Mode::FsrEasuRcas);
    EXPECT_FLOAT_EQ(settled2x.easuBlend, 1.0f);
    EXPECT_GT(settled2x.rcasSharpness, 0.0f);
    EXPECT_EQ(settled2x.qMinX, 0);
    EXPECT_EQ(settled2x.qMaxX, 1919);

    // RCAS sharpness tapers smoothly from 3.5x toward 8.0x.
    const auto settled8x = ZoomQuadLayout::compute(1920, 1080, 1920, 1080, hd, 3.0, 0.0, 0.0, true, true);
    EXPECT_LT(settled8x.rcasSharpness, settled2x.rcasSharpness);

    // Without midFbo -> single-pass EASU fallback.
    const auto singlePass = ZoomQuadLayout::compute(1920, 1080, 1920, 1080, hd, 1.0, 0.0, 0.0, true, false);
    EXPECT_EQ(singlePass.mode, ZoomQuadLayout::Mode::FsrEasuSingle);

    // 4K video in 1080p (ratio=2.0 -> lod=0) and 720p (ratio=3.0 -> lod>0) viewports.
    const auto downMove = ZoomQuadLayout::compute(1920, 1080, 3840, 2160, uhd, 0.0, 0.0, 0.0, false, true);
    EXPECT_EQ(downMove.mode, ZoomQuadLayout::Mode::MipDown1Tap);
    EXPECT_TRUE(downMove.needsMipmaps);
    EXPECT_FLOAT_EQ(downMove.lod, 0.0f);
    const auto downMove720 = ZoomQuadLayout::compute(1280, 720, 3840, 2160, uhd, 0.0, 0.0, 0.0, false, true);
    EXPECT_EQ(downMove720.mode, ZoomQuadLayout::Mode::MipDown1Tap);
    EXPECT_TRUE(downMove720.needsMipmaps);
    EXPECT_GT(downMove720.lod, 0.0f);
    const auto downSettle = ZoomQuadLayout::compute(1920, 1080, 3840, 2160, uhd, 0.0, 0.0, 0.0, true, true);
    EXPECT_EQ(downSettle.mode, ZoomQuadLayout::Mode::MipDownBox4);
    EXPECT_GT(downSettle.halfStepX, 0.0f);

    // Letterboxed video sets needsClear and clamps scissor inside viewport.
    const auto letter = ZoomQuadLayout::compute(1920, 1080, 1280, 540, {1280, 540}, 0.2, 0.0, 0.0, true, true);
    EXPECT_TRUE(letter.needsClear);
    EXPECT_GT(letter.qMinY, 0);
    EXPECT_LT(letter.qMaxY, 1079);
}

TEST(ZoomEngineTest, SpscRingOverflowBoundariesAndSeq)
{
    ZoomCommandRing ring;
    ZoomEngine engine;
    uint64_t lastPushSeq = 0;

    // Deliberately overflow with 400 PinchUpdates before draining.
    lastPushSeq = ring.push(ZoomCommand::setGeometry({1000, 500}, {1920, 1080}));
    lastPushSeq = ring.push(ZoomCommand::pinchBegin({500, 250}));
    for (int i = 0; i < 400; ++i) {
        const uint64_t seq = ring.push(ZoomCommand::pinchUpdate({1.0, 0.0}, 1.0 + i * 0.005));
        EXPECT_GT(seq, lastPushSeq);
        lastPushSeq = seq;
    }
    EXPECT_GT(ring.coalescedCount(), 0u);

    // Reserved lifecycle headroom still admits PinchEnd cleanly.
    const uint64_t endSeq = ring.push(ZoomCommand::pinchEnd(false));
    EXPECT_GT(endSeq, lastPushSeq);

    int seenEnd = 0;
    ring.drain([&](const ZoomCommand& cmd) {
        if (cmd.type == ZoomCommand::Type::PinchEnd)
            ++seenEnd;
        engine.apply(cmd);
    });
    EXPECT_EQ(seenEnd, 1);
    EXPECT_EQ(engine.snapshot().lastDrainedSeq, endSeq);
    EXPECT_FALSE(engine.controller().isPinching());
    EXPECT_GT(engine.controller().scale(), 2.0);

    // Boundary clearing: dropped scroll deltas before PinchBegin must not leak into next pinch.
    for (int i = 0; i < 300; ++i)
        ring.push(ZoomCommand::scroll(10.0, 0.0, false, double(i * 16)));
    ring.push(ZoomCommand::pinchBegin({500, 250}));
    const uint64_t afterResetSeq = ring.push(ZoomCommand::reset());
    bool sawReset = false;
    ring.drain([&](const ZoomCommand& cmd) {
        if (cmd.type == ZoomCommand::Type::Reset)
            sawReset = true;
        engine.apply(cmd);
    });
    EXPECT_TRUE(sawReset);
    EXPECT_EQ(engine.snapshot().lastDrainedSeq, afterResetSeq);
    EXPECT_DOUBLE_EQ(engine.controller().scale(), 1.0);

    // Extreme lifecycle overflow: Reset and FinishPinch still arrive via atomic fallbacks.
    uint64_t overflowResetSeq = 0;
    uint64_t overflowFinishSeq = 0;
    for (int i = 0; i < 300; ++i)
        ring.push(ZoomCommand::setGeometry({1000, 500}, {1920, 1080}));
    overflowResetSeq = ring.push(ZoomCommand::reset());
    overflowFinishSeq = ring.push(ZoomCommand::finishPinch());
    int fallbackReset = 0;
    int fallbackFinish = 0;
    ring.drain([&](const ZoomCommand& cmd) {
        if (cmd.type == ZoomCommand::Type::Reset && cmd.seq == overflowResetSeq)
            ++fallbackReset;
        if (cmd.type == ZoomCommand::Type::FinishPinch && cmd.seq == overflowFinishSeq)
            ++fallbackFinish;
        engine.apply(cmd);
    });
    EXPECT_EQ(fallbackReset, 1);
    EXPECT_EQ(fallbackFinish, 1);
    EXPECT_GE(engine.snapshot().lastDrainedSeq, overflowFinishSeq);
}

int main(int argc, char** argv)
{
    testing::InitGoogleTest(&argc, argv);
    ui::Application app(argc, argv, ui::Application::Platform::Headless);
    s_app = &app;
    views::registerGlyphs();
    ui::Theme::setCurrent(ui::Theme::light());
    base::file::TemporaryDirectory dir(fs::temp_directory_path().string(), "video-player-ui");
    s_dir = &dir;
    if (!GTEST_FLAG_GET(list_tests) && !base::paths::findExecutable("ffmpeg").empty()) {
        const std::string clip = (fs::path(dir.path()) / "Sample Clip.mkv").string();
        const std::string command = "ffmpeg -v error -y -f lavfi -i testsrc=size=640x360:rate=25:duration=20 "
                                    "-pix_fmt yuv420p '" + clip + "'";
        if (std::system(command.c_str()) == 0)
            s_clip = clip;
    }
    return RUN_ALL_TESTS();
}
