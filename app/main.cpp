// Avatar Thrift Store - xsdk homebrew for modded consoles.
//
// "Unlock Items": browses the AvatarItems folder next to the app (folders as a
// list, items as tiles with their previews, a search over all folder names)
// and unlocks items for the shared online XUID (patched, then copied to
// Content\0000000000000000\AAAAAAAA\00009000 on the hard disk or a USB stick,
// picked in the dialog; the app's own drive first).
// "Activate Offline Profile": gives an offline profile that XUID, the way
// 360mpGui's offline-to-online maker does, and re-signs it with this
// console's own key. Opening "Unlock Items" offers that for a signed-in offline
// profile too, signing it out first. The README's "Key findings" describe the
// formats behind both.
//
// Controls: D-pad/left stick to move, LB/RB a page, A to open or unlock, X to unlock
// all items in a folder, B to go back, Y to search, BACK to quit.

#include "gfx.h"
#include "items.h"
#include "menu_art.h"
#include "profiles.h"
#include "screenshot.h"
#include "theme.h"
#include "../core/account.h"
#include "stb_image.h"

#include "xsdk/kernel.h"
#include "xsdk/log.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <time.h>

#include <algorithm>
#include <string>
#include <vector>

static const char* kAppName = "Avatar Thrift Store";
static const int kMenuCards = 3;
static const u32 kToastMs = 2500;
static const size_t kMaxQuery = 30;
// Work done per frame by jobs that run in slices ("Unlock all", scanning
// folders) before the screen is drawn and the pad read again. A file being
// unlocked is always finished, so a slice can run over by one item.
static const u32 kWorkSliceMs = 100;
// Grace period before a sliced scan shows "Working...", so fast folders open
// without flashing a pop-up for a split second.
static const u32 kWorkingDelayMs = 200;

// ---------------------------------------------------------------------------
// Input

enum Button
{
    kButtonUp = INPUT_GAMEPAD_DPAD_UP,
    kButtonDown = INPUT_GAMEPAD_DPAD_DOWN,
    kButtonLeft = INPUT_GAMEPAD_DPAD_LEFT,
    kButtonRight = INPUT_GAMEPAD_DPAD_RIGHT,
    kButtonStart = INPUT_GAMEPAD_START,
    kButtonBack = INPUT_GAMEPAD_BACK,
    kButtonLB = INPUT_GAMEPAD_LEFT_SHOULDER,
    kButtonRB = INPUT_GAMEPAD_RIGHT_SHOULDER,
    kButtonA = INPUT_GAMEPAD_A,
    kButtonB = INPUT_GAMEPAD_B,
    kButtonX = INPUT_GAMEPAD_X,
    kButtonY = INPUT_GAMEPAD_Y,
};

static const u16 kRepeating = kButtonUp | kButtonDown | kButtonLeft | kButtonRight | kButtonLB | kButtonRB | kButtonX;

static u32 NowMs()
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (u32)(now.tv_sec * 1000 + now.tv_nsec / 1000000);
}

// Buttons newly pressed since the last poll; directions, the shoulders and X
// (delete on the keyboard) repeat while held.
class Pad
{
public:
    Pad() : m_held(0), m_repeatAt(0), m_triggersHeld(false), m_screenshot(false) {}

    // True once when both triggers have just been pulled, the screenshot
    // shortcut (the app uses the triggers for nothing else).
    bool ScreenshotPressed() const { return m_screenshot; }

    u16 Poll()
    {
        u16 buttons = 0;
        bool triggers = false;
        for (uint32_t user = 0; user < 4; user++)
        {
            INPUT_STATE state;
            if (XamInputGetState(user, 0, &state) != ERROR_SUCCESS)
                continue;
            if (state.gamepad.left_trigger > 128 && state.gamepad.right_trigger > 128)
                triggers = true;
            buttons |= state.gamepad.buttons;
            if (state.gamepad.thumb_ly > 16000)
                buttons |= kButtonUp;
            if (state.gamepad.thumb_ly < -16000)
                buttons |= kButtonDown;
            if (state.gamepad.thumb_lx < -16000)
                buttons |= kButtonLeft;
            if (state.gamepad.thumb_lx > 16000)
                buttons |= kButtonRight;
        }
        u16 pressed = buttons & ~m_held;
        u32 now = NowMs();
        if (pressed & kRepeating)
            m_repeatAt = now + 400;
        else if ((buttons & kRepeating) && now >= m_repeatAt)
        {
            pressed |= buttons & kRepeating;
            m_repeatAt = now + 90;
        }
        m_held = buttons;
        m_screenshot = triggers && !m_triggersHeld;
        m_triggersHeld = triggers;
        return pressed;
    }

private:
    u16 m_held;
    u32 m_repeatAt;
    bool m_triggersHeld;
    bool m_screenshot;
};

// ---------------------------------------------------------------------------
// Drawing helpers

static u32 NameHash(const std::string& text)
{
    u32 hash = 5381;
    for (size_t i = 0; i < text.size(); i++)
        hash = hash * 33 + (u32)tolower((unsigned char)text[i]);
    return hash;
}

// The font has one weight; drawing it twice, a pixel apart, makes it bold.
static void DrawBoldText(Canvas& c, int x, int y, const std::string& text, u32 color, int scale = 1, int maxWidth = 0)
{
    c.DrawText(x, y, text, color, scale, maxWidth);
    c.DrawText(x + 1, y, text, color, scale, maxWidth);
}

// Text centred on `centerX`, cut to `maxWidth`.
static void DrawTextCenteredAt(Canvas& c, int centerX, int y, const std::string& text, u32 color, int maxWidth)
{
    int width = Canvas::TextWidth(text);
    width = width < maxWidth ? width : maxWidth;
    c.DrawText(centerX - width / 2, y, text, color, 1, maxWidth);
}

// Splits `text` at spaces into lines no wider than `maxWidth`.
static std::vector<std::string> WrapText(const std::string& text, int maxWidth)
{
    std::vector<std::string> lines;
    std::string line;
    size_t start = 0;
    while (start <= text.size())
    {
        size_t end = text.find(' ', start);
        if (end == std::string::npos)
            end = text.size();
        std::string word = text.substr(start, end - start);
        std::string longer = line.empty() ? word : line + " " + word;
        if (!line.empty() && Canvas::TextWidth(longer) > maxWidth)
        {
            lines.push_back(line);
            line = word;
        }
        else
            line = longer;
        start = end + 1;
    }
    if (!line.empty())
        lines.push_back(line);
    return lines;
}

// A tick in a box of about 15 x 11 `unit`s.
static void DrawTick(Canvas& c, int x, int y, int unit, u32 color)
{
    int t = 3 * unit;
    for (int i = 0; i < 5 * unit; i++)
        c.FillRect(x + i, y + 6 * unit + i, t, t, color);
    for (int i = 0; i < 10 * unit; i++)
        c.FillRect(x + 5 * unit + i, y + 11 * unit - i, t, t, color);
}

// A card with a soft shadow. A selected one gets a green rim and, with
// `lift`, rises a little; returns the card's top as drawn.
static int DrawCard(Canvas& c, int x, int y, int w, int h, int radius, bool selected, bool lift, u32 fill = kColorCard)
{
    if (selected && lift)
        y -= 4;
    // The shadow shows only below the card, so only its bottom part is drawn
    // (blending the whole card area twice is slow on the console).
    int drop = selected && lift ? 8 : 4;
    int part = 2 * radius + 2;
    part = part < h ? part : h;
    c.FillRoundRect(x - 1, y + h + drop + 1 - part, w + 2, part, radius + 1, 0x30000000);
    c.FillRoundRect(x, y + h + drop - part, w, part, radius, 0x40000000);
    if (selected)
        c.FillRoundRect(x - 4, y - 4, w + 8, h + 8, radius + 4, kColorGreen);
    c.FillRoundRect(x, y, w, h, radius, fill);
    return y;
}

// Background: a dark gradient with a faint warm glow behind the title, drawn
// once, then copied.
static void DrawBackground(Canvas& c)
{
    static std::vector<u32> s_background;
    if (!s_background.empty())
    {
        c.LoadFrom(s_background);
        return;
    }
    c.FillGradient(0, 0, c.Width(), c.Height(), kColorSkyTop, kColorSkyBottom);
    // Many faint discs, smaller towards the middle, so the glow fades out smoothly.
    for (int radius = 420; radius > 0; radius -= 20)
        c.FillCircle(260, 20, radius, kColorGlow);
    c.SaveTo(&s_background);
}

static void DrawHeader(Canvas& c, const std::string& subtitle)
{
    DrawBackground(c);
    int titleX = kMarginX;
    DrawBoldText(c, titleX + 2, 52, kAppName, 0x60000000, 2);
    DrawBoldText(c, titleX, 50, kAppName, kColorText, 2);
    // The current place, if any, on a small label.
    if (!subtitle.empty())
    {
        int chipX = titleX + Canvas::TextWidth(kAppName, 2) + 28;
        int chipW = Canvas::TextWidth(subtitle) + 40;
        int maxW = c.Width() - kMarginX - chipX;
        chipW = chipW < maxW ? chipW : maxW;
        c.FillRoundRect(chipX, 62, chipW, 44, 22, kColorCard);
        c.DrawText(chipX + 20, 68, subtitle, kColorDim, 1, chipW - 40);
    }
    c.FillRect(kMarginX, 128, c.Width() - 2 * kMarginX, 2, kColorLine);
}

// A controller button: a coloured disc for A/B/X/Y, a grey pill for the rest.
// Returns its width.
static int DrawButtonGlyph(Canvas& c, int x, int y, const std::string& button)
{
    if (button.size() == 1)
    {
        u32 color = button == "A" ? kColorGreen : button == "B" ? kColorButtonB : button == "X" ? kColorButtonX : kColorButtonY;
        c.FillCircle(x + 18, y + 18, 18, color);
        c.DrawText(x + 10, y + 2, button, kColorWhite);
        c.DrawText(x + 11, y + 2, button, kColorWhite);
        return 36;
    }
    int w = Canvas::TextWidth(button) + 24;
    c.FillRoundRect(x, y, w, 36, 18, kColorButtonPill);
    c.DrawText(x + 12, y + 2, button, kColorWhite);
    return w;
}

// Hints such as "A choose   B back": three spaces apart, each starting with its button.
static void DrawHints(Canvas& c, int x, int y, const std::string& hints)
{
    size_t start = 0;
    while (start < hints.size())
    {
        size_t end = hints.find("   ", start);
        if (end == std::string::npos)
            end = hints.size();
        std::string hint = hints.substr(start, end - start);
        size_t space = hint.find(' ');
        std::string label = space == std::string::npos ? "" : hint.substr(space + 1);
        x += DrawButtonGlyph(c, x, y, hint.substr(0, space)) + 10;
        c.DrawText(x, y + 2, label, kColorText);
        x += Canvas::TextWidth(label) + 36;
        start = end + 3;
    }
}

static void DrawFooter(Canvas& c, const std::string& hints)
{
    DrawHints(c, kMarginX, kFooterY, hints);
}

// An unlocked item's mark: a white tick on a 34 px green disc, its top-left
// corner at x, y (the same size as the body type badge).
static void DrawUnlockedMark(Canvas& c, int x, int y)
{
    c.FillCircle(x + 17, y + 20, 17, 0x30000000);
    c.FillCircle(x + 17, y + 17, 17, kColorGreen);
    DrawTick(c, x + 8, y + 9, 1, kColorWhite);
}

// "M" or "F" on a 34 px white disc, its top-left corner at x, y; nothing for
// items of another (or no known) body type.
static void DrawBodyBadge(Canvas& c, int x, int y, AvatarBodyType body)
{
    if (body != kAvatarBodyMale && body != kAvatarBodyFemale)
        return;
    const char* letter = body == kAvatarBodyMale ? "M" : "F";
    c.FillCircle(x + 17, y + 20, 17, 0x30000000);
    c.FillCircle(x + 17, y + 17, 17, kColorWhite);
    DrawBoldText(c, x + 17 - Canvas::TextWidth(letter) / 2, y + 1, letter, kColorCard);
}

// The item dialog's line about the body type; empty for other body types.
static std::string BodyTypeLine(AvatarBodyType body)
{
    if (body == kAvatarBodyMale)
        return "Male item";
    if (body == kAvatarBodyFemale)
        return "Female item";
    return "";
}

// A folder on a coloured rounded square, in a 64 x 64 cell.
static void DrawFolderIcon(Canvas& c, int x, int y, const std::string& name)
{
    c.FillRoundRect(x + 4, y + 4, 56, 56, 16, kBrights[NameHash(name) % 5]);
    c.FillRoundRect(x + 16, y + 18, 16, 10, 4, kColorWhite);
    c.FillRoundRect(x + 16, y + 23, 32, 22, 5, kColorWhite);
}

// The preview, already scaled to `size` (`scaled`), or a placeholder without one.
static void DrawItemImage(Canvas& c, int x, int y, int size, const Item& item, const std::vector<u32>& scaled)
{
    if (!scaled.empty())
    {
        c.DrawImage(x, y, size, size, &scaled[0]);
        return;
    }
    if (!item.detailsLoaded)
        return;   // still loading: just the spotlight for now
    int box = size * 3 / 4;
    int bx = x + (size - box) / 2;
    int by = y + (size - box) / 2;
    c.FillRoundRect(bx, by, box, box, 20, kColorKey);
    const char* mark = item.error.empty() ? "?" : "!";
    DrawBoldText(c, x + size / 2 - 16, y + size / 2 - 32, mark, item.error.empty() ? kColorDim : kColorBad, 2);
}

// A centred card with a green title band, text lines and pill-shaped options,
// over the dimmed screen; with `icon`, the item's preview sits on the left.
static void DrawDialog(Canvas& c, const std::string& title, const std::vector<std::string>& lines,
                       const std::vector<std::string>& options, int selected, const std::vector<u32>* icon = NULL)
{
    const int band = 64;
    const int imageSize = 152;
    bool image = icon != NULL;
    int w = image ? 940 : 860;
    int body = (int)lines.size() * 40 + 16 + (int)options.size() * 56;
    if (image && body < imageSize + 8)
        body = imageSize + 8;
    int h = band + 20 + body + 16;
    int x = (c.Width() - w) / 2;
    int y = (c.Height() - h) / 2;
    c.FillRect(0, 0, c.Width(), c.Height(), kColorShade);
    DrawCard(c, x, y, w, h, 24, false, false);
    c.FillRoundRect(x, y, w, band, 24, kColorGreen);
    c.FillRect(x, y + band - 24, w, 24, kColorGreen);
    DrawBoldText(c, x + 32, y + 16, title, kColorWhite, 1, w - 64);

    int left = x + 32;
    if (image)
    {
        int ix = x + 28;
        int iy = y + band + 20;
        c.FillCircle(ix + imageSize / 2, iy + imageSize / 2, imageSize / 2, kPastels[0]);
        if (!icon->empty())
            c.DrawImageScaled(ix, iy, imageSize, imageSize, &(*icon)[0], kIconSize, kIconSize);
        left = ix + imageSize + 28;
    }
    int right = x + w - 24;
    int ly = y + band + 20;
    for (size_t i = 0; i < lines.size(); i++, ly += 40)
        c.DrawText(left, ly, lines[i], kColorText, 1, right - 8 - left);
    ly += 16;
    for (size_t i = 0; i < options.size(); i++, ly += 56)
    {
        bool picked = (int)i == selected;
        c.FillRoundRect(left - 8, ly - 7, right - left + 8, 46, 23, picked ? kColorGreen : kColorKey);
        if (picked)
            DrawBoldText(c, left + 16, ly, options[i], kColorWhite, 1, right - left - 32);
        else
            c.DrawText(left + 16, ly, options[i], kColorText, 1, right - left - 32);
    }
}

// Scrolls `scroll` (pixels) so that [top, top + height) is inside a view of `viewHeight`.
static int ScrollToShow(int top, int height, int scroll, int viewHeight)
{
    if (top < scroll)
        return top;
    if (top + height > scroll + viewHeight)
        return top + height - viewHeight;
    return scroll;
}

// A thin bar on the right edge when the content is taller than the view.
static void DrawScrollBar(Canvas& c, int contentHeight, int scroll)
{
    int viewHeight = kViewBottom - kListTop;
    if (contentHeight <= viewHeight)
        return;
    int x = c.Width() - kMarginX + 24;
    c.FillRoundRect(x, kListTop, 8, viewHeight, 4, kColorLine);
    int barHeight = viewHeight * viewHeight / contentHeight;
    barHeight = barHeight < 24 ? 24 : barHeight;
    int barTop = kListTop + (viewHeight - barHeight) * scroll / (contentHeight - viewHeight);
    c.FillRoundRect(x, barTop, 8, barHeight, 4, kColorGreen);
}

// ---------------------------------------------------------------------------
// On-screen keyboard

static const char* kKeyRows[3] = { "ABCDEFGHIJKLM", "NOPQRSTUVWXYZ", "0123456789-'&" };
static const int kKeyColumns = 13;
static const char* kKeyActions[4] = { "Space", "Delete", "Clear", "Show results" };
static const int kKeyActionCount = 4;

// ---------------------------------------------------------------------------
// The app

enum ScreenId
{
    kScreenMenu,
    kScreenItems,
    kScreenSearchResults,
    kScreenProfiles,
};

enum Overlay
{
    kOverlayNone,
    kOverlayItemActions,
    kOverlayAddAllActions,
    kOverlayFilter,
    kOverlayConfirmActivate,
    kOverlayConfirmSignedInActivate,
    kOverlayConfirmRepair,
    kOverlayConfirmRestore,
    kOverlayConfirmRelicense,
    kOverlayMessage,
    kOverlayWorking,
    kOverlayKeyboard,
};

enum PendingWork
{
    kWorkNone,
    kWorkOpenItems,
    kWorkScanItems,
    kWorkInstall,
    kWorkUninstall,
    kWorkInstallAll,
    kWorkIndexFolders,
    kWorkScanProfiles,
    kWorkActivate,
    kWorkSignOutAndActivate,
    kWorkRepairAndActivate,
    kWorkRestoreBackup,
    kWorkRelicenseAll,
    kWorkScreenshot,
};

// Where the item screen was, to come back to it.
struct ItemPosition
{
    std::string folder;
    int selected;
    int scroll;
    bool toResults;     // B goes back to the search results instead
};

// How FinishScanFolder updates m_positions once a delayed folder scan completes.
enum PendingNav
{
    kNavOpen,
    kNavBack,
    kNavRestoreSearch,
};

enum BodyFilter
{
    kBodyFilterAll,
    kBodyFilterMale,
    kBodyFilterFemale,
};

enum StatusFilter
{
    kStatusFilterAll,
    kStatusFilterNotUnlocked,
    kStatusFilterUnlocked,
};

struct SearchItemMatch
{
    std::string name;
    std::string path;
    AvatarBodyType body;
    bool installed;
};

class App
{
public:
    App(Screen& screen) : m_screen(screen), m_screenId(kScreenMenu), m_overlay(kOverlayNone), m_work(kWorkNone),
        m_workShown(false), m_openItemsFolderPhase(false), m_stopInstallAll(false), m_stopRelicense(false), m_menuIndex(0), m_selected(0), m_scroll(0),
        m_bodyFilter(kBodyFilterAll), m_statusFilter(kStatusFilterAll),
        m_pendingNav(kNavOpen), m_pendingSelected(0), m_pendingScroll(0), m_pendingFromResults(false),
        m_folderIndexBuilt(false), m_keyRow(0), m_keyColumn(0), m_resultIndex(0), m_resultScroll(0), m_driveIndex(0), m_profileIndex(0), m_profileScroll(0),
        m_signedInFromProfiles(false), m_repairSignedOut(false), m_optionIndex(0), m_toastUntil(0), m_quit(false), m_dirty(true) {}


    bool Quit() const { return m_quit; }

    // True once after anything on screen changed.
    bool TakeDirty()
    {
        bool dirty = m_dirty;
        m_dirty = false;
        return dirty;
    }

    // Hides the notification once its time is up.
    void Tick()
    {
        if (m_toastUntil && NowMs() >= m_toastUntil)
        {
            m_toastUntil = 0;
            m_dirty = true;
        }
    }

    void HandleInput(u16 pressed)
    {
        if (!pressed)
            return;
        if (m_overlay == kOverlayWorking || m_work != kWorkNone)
        {
            // Only "Unlock all" and "Re-license" can stop between items; BACK
            // stops them too rather than quitting in the middle.
            if (m_work == kWorkInstallAll && (pressed & (kButtonB | kButtonBack)))
                m_stopInstallAll = true;
            if (m_work == kWorkRelicenseAll && (pressed & (kButtonB | kButtonBack)))
                m_stopRelicense = true;
            return;
        }
        if (pressed & kButtonBack)
        {
            m_quit = true;
            return;
        }
        if (m_overlay != kOverlayNone)
            HandleOverlay(pressed);
        else if (m_screenId == kScreenMenu)
            HandleMenu(pressed);
        else if (m_screenId == kScreenItems)
            HandleItems(pressed);
        else if (m_screenId == kScreenSearchResults)
            HandleResults(pressed);
        else
            HandleProfiles(pressed);
        m_dirty = true;
    }

    // Runs work queued by the input handlers. Immediate work waits until
    // "Working..." has been drawn once; delayed sliced jobs run their first
    // slice right away and only show "Working..." if they outlast kWorkingDelayMs.
    void RunPendingWork()
    {
        if (m_work == kWorkNone)
            return;
        bool showingOverlay = m_overlay == kOverlayWorking;
        if (showingOverlay && !m_workShown)
            return;
        PendingWork work = m_work;
        m_work = kWorkNone;
        m_overlay = kOverlayNone;
        switch (work)
        {
        case kWorkOpenItems:
            ContinueOpenItems(showingOverlay);
            break;
        case kWorkScanItems:
            ContinueScanFolder(showingOverlay);
            break;
        case kWorkInstall:
            Install();
            break;
        case kWorkUninstall:
            Uninstall();
            break;
        case kWorkInstallAll:
            ContinueInstallAll();
            break;
        case kWorkIndexFolders:
            ContinueIndexFolders(showingOverlay);
            break;
        case kWorkScanProfiles:
            ContinueScanProfiles(showingOverlay);
            break;
        case kWorkActivate:
            Activate(m_profiles[m_profileIndex], false, false);
            break;
        case kWorkSignOutAndActivate:
            SignOutAndActivate();
            break;
        case kWorkRepairAndActivate:
            Activate(RepairProfile(), m_repairSignedOut, true);
            break;
        case kWorkRestoreBackup:
            RestoreBackup();
            break;
        case kWorkRelicenseAll:
            ContinueRelicenseAll();
            break;
        case kWorkScreenshot:
            SaveTakenScreenshot();
            break;
        case kWorkNone:
            break;
        }
        m_dirty = true;
    }

    void Draw()
    {
        Canvas& c = m_screen.canvas();
        if (m_screenId == kScreenMenu)
            DrawMenu(c);
        else if (m_screenId == kScreenItems)
            DrawItems(c);
        else if (m_screenId == kScreenSearchResults)
            DrawResults(c);
        else
            DrawProfiles(c);

        if (m_overlay == kOverlayItemActions && SelectedItem())
        {
            const Item& item = *SelectedItem();
            std::vector<std::string> lines(1, item.name);
            std::vector<std::string> options;
            if (DriveRows())
                options.push_back(DriveOption());
            options.push_back(item.installed ? "Unlock again" : "Unlock");
            if (item.installed)
                options.push_back("Uninstall");
            options.push_back("Cancel");
            std::string drives;
            for (size_t i = 0; i < item.installedOn.size(); i++)
                drives += (i ? ", " : "") + item.installedOn[i];
            lines.push_back(item.installed ? "Already unlocked for every profile (" + drives + ")"
                                           : "Not unlocked - unlocks it for every profile");
            std::string body = BodyTypeLine(item.body);
            if (!body.empty())
                lines.push_back(body);
            DrawDialog(c, "Avatar item", lines, options, m_optionIndex, &item.icon);
        }
        else if (m_overlay == kOverlayAddAllActions)
        {
            std::vector<std::string> lines;
			lines.push_back("Unlock every item in this folder and below?");
            std::vector<std::string> options;
            if (DriveRows())
                options.push_back(DriveOption());
            options.push_back("Unlock all");
            options.push_back("Cancel");
            DrawDialog(c, "Unlock all items", lines, options, m_optionIndex);
        }
        else if (m_overlay == kOverlayFilter)
        {
            std::vector<std::string> lines(1, "Filter items shown in this folder:");
            std::vector<std::string> options;
            options.push_back(BodyFilterOption());
            options.push_back(StatusFilterOption());
            options.push_back("Done");
            DrawDialog(c, "Filter items", lines, options, m_optionIndex);
        }
        else if (m_overlay == kOverlayConfirmActivate && m_profileIndex < (int)m_profiles.size())
        {
            const ProfileEntry& p = m_profiles[m_profileIndex];
            std::vector<std::string> lines;
            lines.push_back("Do you want to activate the profile");
            lines.push_back(p.info.gamertag + "?");
            std::vector<std::string> options;
            options.push_back("Activate " + p.info.gamertag);
            options.push_back("Cancel");
            DrawDialog(c, "Activate offline profile", lines, options, m_optionIndex);
        }
        else if (m_overlay == kOverlayConfirmSignedInActivate)
        {
            const std::string& gamertag = m_signedInOffline.info.gamertag;
            std::vector<std::string> lines;
            lines.push_back(gamertag + " is an offline profile.");
            lines.push_back("You need to activate it to unlock avatar items.");
            lines.push_back("Do you want to log out and activate the profile?");
            std::vector<std::string> options;
            options.push_back("Activate " + gamertag);
            options.push_back("Not now");
            DrawDialog(c, "Activate signed-in profile?", lines, options, m_optionIndex);
        }
        else if (m_overlay == kOverlayConfirmRepair)
        {
            std::vector<std::string> lines;
            lines.push_back("This profile appears to be out of sync.");
            lines.push_back("It was probably edited with another tool.");
            lines.push_back("You may attempt an automatic repair.");
            lines.push_back("A backup of your profile is made first.");
            std::vector<std::string> options;
            options.push_back("Repair and activate");
            options.push_back("Cancel");
            DrawDialog(c, "Repair " + RepairProfile().info.gamertag + "?", lines, options, m_optionIndex);
        }
        else if (m_overlay == kOverlayConfirmRestore && m_profileIndex < (int)m_profiles.size())
        {
            const ProfileEntry& p = m_profiles[m_profileIndex];
            std::vector<std::string> lines;
            lines.push_back("Restore " + p.info.gamertag + " from its latest backup?");
            lines.push_back("Backup: " + ShownPath(p.latestBackup));
            if (p.signedIn)
                lines.push_back("It will be signed out first.");
            std::vector<std::string> options;
            options.push_back("Restore backup");
            options.push_back("Cancel");
            DrawDialog(c, "Restore profile backup", lines, options, m_optionIndex);
        }
        else if (m_overlay == kOverlayConfirmRelicense)
        {
            std::vector<std::string> lines;
            lines.push_back("Update all already-installed avatar items");
            lines.push_back("so every profile on this console can wear them?");
            lines.push_back("Items already up to date are skipped.");
            std::vector<std::string> options;
            options.push_back("Re-license installed items");
            options.push_back("Cancel");
            DrawDialog(c, "Re-license installed items", lines, options, m_optionIndex);
        }

        else if (m_overlay == kOverlayMessage)
            DrawDialog(c, m_messageTitle, m_messageLines, std::vector<std::string>(1, "OK"), 0);
        else if (m_overlay == kOverlayKeyboard)
            DrawKeyboard(c);
        else if (m_overlay == kOverlayWorking)
        {
            std::vector<std::string> lines(1, m_workText);
            if (!m_workHint.empty())
                lines.push_back(m_workHint);
            DrawDialog(c, "Working...", lines, std::vector<std::string>(), -1);
            m_workShown = true;
        }

        if (m_toastUntil && m_overlay == kOverlayNone)
            DrawToast(c);
    }

private:
    void StartWork(PendingWork work, const std::string& text)
    {
        m_work = work;
        m_workBaseText = text;
        m_workText = text;
        m_workHint.clear();
        m_workShown = false;
        m_overlay = kOverlayWorking;
    }

    // Starts a sliced job without showing "Working..." yet; the dialog only
    // appears if the job doesn't finish within kWorkingDelayMs.
    void StartDelayedWork(PendingWork work, const std::string& text)
    {
        m_work = work;
        m_workBaseText = text;
        m_workText = text;
        m_workHint.clear();
        m_workShown = false;
    }

    void ShowMessage(const std::string& title, const std::vector<std::string>& lines)
    {
        m_messageTitle = title;
        m_messageLines = lines;
        m_overlay = kOverlayMessage;
    }

    // A short notification at the bottom that goes away by itself.
    void ShowToast(const std::string& title, const std::string& text, const std::vector<u32>& icon)
    {
        m_toastTitle = title;
        m_toastText = text;
        m_toastIcon = icon;
        m_toastUntil = NowMs() + kToastMs;
    }

    // A bar over the info and hint lines at the bottom, so it hides nothing of the list.
    void DrawToast(Canvas& c)
    {
        int x = kMarginX - 16;
        int y = kViewBottom + 4;
        int w = c.Width() - 2 * x;
        int h = 684 - y;   // down to the bottom of the title-safe area
        DrawCard(c, x, y, w, h, h / 2, false, false, kColorGreen);
        int iconSize = h - 16;
        int iconX = x + 12;
        c.FillCircle(iconX + iconSize / 2, y + h / 2, iconSize / 2, kColorWhite);
        if (m_toastIcon.empty())
            DrawTick(c, iconX + iconSize / 2 - 18, y + h / 2 - 15, 2, kColorGreen);
        else
            c.DrawImageScaled(iconX + 4, y + 12, iconSize - 8, iconSize - 8, &m_toastIcon[0], kIconSize, kIconSize);
        int textX = iconX + iconSize + 24;
        int textY = y + (h - 32) / 2;
        DrawBoldText(c, textX, textY, m_toastTitle, kColorWhite);
        int nameX = textX + Canvas::TextWidth(m_toastTitle) + 32;
        c.DrawText(nameX, textY, m_toastText, kColorWhite, 1, x + w - 40 - nameX);
    }

    // --- start menu

    void HandleMenu(u16 pressed)
    {
        if (pressed & (kButtonLeft | kButtonUp))
            m_menuIndex = (m_menuIndex + kMenuCards - 1) % kMenuCards;
        if (pressed & (kButtonRight | kButtonDown))
            m_menuIndex = (m_menuIndex + 1) % kMenuCards;
        if (!(pressed & kButtonA))
            return;
        if (m_menuIndex == 0)
            StartOpenItems();
        else if (m_menuIndex == 1)
        {
            m_scanProfiles.Start();
            StartDelayedWork(kWorkScanProfiles, "Looking for profiles...");
        }
        else
            OpenAvatarEditor();
    }

    // The editor works on a signed-in profile's avatar. The system then ends
    // this app; if the app is still running, the system's answer is shown.
    void OpenAvatarEditor()
    {
        std::string gamertag;
        int user = FirstSignedInUser(&gamertag);
        if (user < 0)
        {
            ShowMessage("No profile signed in", std::vector<std::string>(1, "Please sign in to jump to the avatar editor."));
            return;
        }
        u32 result = LaunchAvatarEditor(user);
        char code[64];
        snprintf(code, sizeof code, "The system answered 0x%08X.", (unsigned)result);
        std::vector<std::string> lines(1, "Opening the avatar editor for " + gamertag + ".");
        lines.push_back(code);
        ShowMessage("Avatar Editor", lines);
    }

    // Decodes card `index`'s picture (menu_art.h) to ARGB, scaled to w x h if
    // the cards aren't the size it was made for.
    void LoadMenuArt(int index, int w, int h)
    {
        int sw = 0;
        int sh = 0;
        int channels = 0;
        unsigned char* rgba = stbi_load_from_memory(g_menuArt[index], (int)g_menuArtSize[index], &sw, &sh, &channels, 4);
        if (!rgba)
        {
            xsdk_log_write("menu: picture %d can't be decoded", index);
            return;
        }
        std::vector<u32> argb(sw * sh);
        for (int p = 0; p < sw * sh; p++)
            argb[p] = (u32)rgba[p * 4 + 3] << 24 | (u32)rgba[p * 4] << 16 | (u32)rgba[p * 4 + 1] << 8 | rgba[p * 4 + 2];
        stbi_image_free(rgba);
        if (sw == w && sh == h)
            m_menuArt[index].swap(argb);
        else
            Canvas::ScaleImage(&argb[0], sw, sh, w, h, &m_menuArt[index]);
    }

    void DrawMenu(Canvas& c)
    {
        DrawHeader(c, "");
        static const char* kOptions[kMenuCards] = { "Unlock Items", "Activate Offline Profile", "Avatar Editor" };
        static const char* kHelp[kMenuCards] =
        {
            "Unlock items in AvatarItems for every profile",
            "Get an offline profile ready for unlocked items",
            "Go straight to the dashboard's Avatar Editor",
        };
        const int gap = 30;
        const int w = (c.Width() - 2 * kMarginX + 32 - (kMenuCards - 1) * gap) / kMenuCards;
        const int h = 420;
        const int hero = 190;
        static bool s_artLoaded = false;
        if (!s_artLoaded)
        {
            for (int i = 0; i < kMenuCards; i++)
                LoadMenuArt(i, w, hero);
            s_artLoaded = true;
        }
        for (int i = 0; i < kMenuCards; i++)
        {
            int x = kMarginX - 16 + i * (w + gap);
            int y = DrawCard(c, x, 168, w, h, 28, i == m_menuIndex, true);
            if (m_menuArt[i].size() == (size_t)(w * hero))
                c.DrawImage(x, y, w, hero, &m_menuArt[i][0]);
            else
            {
                c.FillRoundRect(x, y, w, hero, 28, kHero[i]);
                c.FillRect(x, y + hero - 28, w, 28, kHero[i]);
            }
            int ty = y + hero + 20;
            std::vector<std::string> title = WrapText(kOptions[i], w - 56);
            for (size_t l = 0; l < title.size(); l++, ty += 34)
                DrawBoldText(c, x + 28, ty, title[l], kColorText);
            ty += 12;
            std::vector<std::string> help = WrapText(kHelp[i], w - 56);
            for (size_t l = 0; l < help.size(); l++, ty += 34)
                c.DrawText(x + 28, ty, help[l], kColorDim);
        }
        DrawFooter(c, "A select   BACK quit");
    }

    // --- items: a list of the folders above a grid of item tiles; X unlocks them all

    int ListRows() const { return (int)m_listing.folders.size(); }

    // Whether "Unlock all" (X) has anything to look through: items here or subfolders.
    bool CanUnlockAll() const { return !m_listing.folders.empty() || !m_listing.items.empty(); }

    int Tiles() const { return (int)m_visibleItems.size(); }

    int SelectedItemIndex() const
    {
        int tile = m_selected - ListRows();
        if (tile < 0 || tile >= Tiles())
            return -1;
        return m_visibleItems[tile];
    }

    bool FilterActive() const { return m_bodyFilter != kBodyFilterAll || m_statusFilter != kStatusFilterAll; }

    std::string BodyFilterOption() const
    {
        const char* name = m_bodyFilter == kBodyFilterMale ? "Male" : m_bodyFilter == kBodyFilterFemale ? "Female" : "All";
        return std::string("Body type:  < ") + name + " >";
    }

    std::string StatusFilterOption() const
    {
        const char* name = m_statusFilter == kStatusFilterNotUnlocked ? "Not unlocked"
                         : m_statusFilter == kStatusFilterUnlocked    ? "Unlocked"
                                                                      : "All";
        return std::string("Status:     < ") + name + " >";
    }

    std::string FilterSummary() const
    {
        std::string s;
        if (m_bodyFilter == kBodyFilterMale)
            s = "Male";
        else if (m_bodyFilter == kBodyFilterFemale)
            s = "Female";
        if (m_statusFilter != kStatusFilterAll)
        {
            if (!s.empty())
                s += ", ";
            s += m_statusFilter == kStatusFilterNotUnlocked ? "Not unlocked" : "Unlocked";
        }
        return s;
    }

    void RebuildVisibleItems()
    {
        m_visibleItems.clear();
        m_visibleItems.reserve(m_listing.items.size());
        for (size_t i = 0; i < m_listing.items.size(); i++)
        {
            const Item& item = m_listing.items[i];
            if (m_bodyFilter == kBodyFilterMale && item.body != kAvatarBodyMale && item.body != kAvatarBodyBoth)
                continue;
            if (m_bodyFilter == kBodyFilterFemale && item.body != kAvatarBodyFemale && item.body != kAvatarBodyBoth)
                continue;
            if (m_statusFilter == kStatusFilterNotUnlocked && item.installed)
                continue;
            if (m_statusFilter == kStatusFilterUnlocked && !item.installed)
                continue;
            m_visibleItems.push_back((int)i);
        }
        int total = ListRows() + Tiles();
        if (m_selected >= total)
            m_selected = total > 0 ? total - 1 : 0;
        ScrollToSelected();
    }

    void SelectItemByPath(const std::string& path)
    {
        int rawIndex = -1;
        for (size_t i = 0; i < m_listing.items.size(); i++)
            if (m_listing.items[i].path == path)
            {
                rawIndex = (int)i;
                break;
            }
        if (rawIndex < 0)
            return;
        for (size_t i = 0; i < m_visibleItems.size(); i++)
            if (m_visibleItems[i] == rawIndex)
            {
                m_selected = ListRows() + (int)i;
                ScrollToSelected();
                return;
            }
        // Hidden by an active filter: clear filters so the chosen item is visible.
        m_bodyFilter = kBodyFilterAll;
        m_statusFilter = kStatusFilterAll;
        RebuildVisibleItems();
        for (size_t i = 0; i < m_visibleItems.size(); i++)
            if (m_visibleItems[i] == rawIndex)
            {
                m_selected = ListRows() + (int)i;
                ScrollToSelected();
                return;
            }
    }

    // Position of element `index` in the scrolled content, from its top.
    void ElementRect(int index, int* x, int* y, int* w, int* h) const
    {
        int rows = ListRows();
        if (index < rows)
        {
            *x = kMarginX - 16;
            *y = index * kRowHeight;
            *w = m_screen.canvas().Width() - 2 * kMarginX + 32;
            *h = kRowHeight;
            return;
        }
        int tile = index - rows;
        *x = (m_screen.canvas().Width() - kTileColumns * kTileWidth) / 2 + (tile % kTileColumns) * kTileWidth;
        *y = rows * kRowHeight + (rows ? 12 : 0) + (tile / kTileColumns) * kTileHeight;
        *w = kTileWidth;
        *h = kTileHeight;
    }

    int ContentHeight() const
    {
        int total = ListRows() + Tiles();
        if (total == 0)
            return 0;
        int x, y, w, h;
        ElementRect(total - 1, &x, &y, &w, &h);
        return y + h;
    }

    const Item* SelectedItem() const
    {
        int idx = SelectedItemIndex();
        return idx < 0 ? NULL : &m_listing.items[idx];
    }

    void ScrollToSelected()
    {
        if (ListRows() + Tiles() == 0)
        {
            m_scroll = 0;
            return;
        }
        int x, y, w, h;
        ElementRect(m_selected, &x, &y, &w, &h);
        // Keep the list's top in view while the first rows are selected.
        if (m_selected == 0)
            y = 0;
        m_scroll = ScrollToShow(y, h, m_scroll, kViewBottom - kListTop);
    }

    void StartOpenItems()
    {
        // The drive picked before stays picked while it's there; the app's own
        // drive comes first otherwise.
        std::string picked = m_drives.empty() ? AppDrive().name : m_drives[m_driveIndex].name;
        m_drives = AvailableDrives();
        m_driveIndex = 0;
        for (size_t i = 0; i < m_drives.size(); i++)
            if (m_drives[i].name == picked)
                m_driveIndex = (int)i;
        m_openItemsFolderPhase = false;
        m_openItemsProfiles.clear();
        m_scanProfiles.Start();
        StartDelayedWork(kWorkOpenItems, "Reading AvatarItems...");
    }

    void ContinueOpenItems(bool showingOverlay)
    {
        u32 budget = showingOverlay ? kWorkSliceMs : kWorkingDelayMs;
        u32 start = NowMs();
        while (NowMs() - start < budget)
        {
            if (!m_openItemsFolderPhase)
            {
                if (!m_scanProfiles.Finished())
                    m_scanProfiles.Step();
                if (m_scanProfiles.Finished())
                {
                    m_scanProfiles.TakeProfiles(&m_openItemsProfiles);
                    m_scanProfiles = ScanProfilesJob();
                    m_licensees = ItemLicensees(m_openItemsProfiles);
                    xsdk_log_write("items: %d licensees", (int)m_licensees.size());
                    m_scanFolder.Start("", m_drives);
                    m_openItemsFolderPhase = true;
                }
            }
            else
            {
                if (!m_scanFolder.Finished())
                    m_scanFolder.Step();
                if (m_scanFolder.Finished())
                {
                    FinishOpenItems();
                    return;
                }
            }
        }
        if (m_openItemsFolderPhase && m_scanFolder.Files() > 0)
        {
            char progress[128];
            snprintf(progress, sizeof progress, "%s (%d / %d)", m_workBaseText.c_str(), m_scanFolder.Done(),
                     m_scanFolder.Files());
            m_workText = progress;
        }
        else
            m_workText = m_workBaseText;
        m_work = kWorkOpenItems;
        m_overlay = kOverlayWorking;
        if (!showingOverlay)
            m_workShown = false;
    }

    void FinishOpenItems()
    {
        m_screenId = kScreenItems;
        m_folder.clear();
        m_positions.clear();
        m_selected = 0;
        m_scroll = 0;
        m_folderIndexBuilt = false;   // the folders may have changed since
        ItemListing listing;
        m_scanFolder.TakeListing(&listing);
        m_scanFolder = ScanFolderJob();
        ApplyListing(&listing);

        // A signed-in offline profile can't wear the items yet: offer to
        // activate it, once per profile while the app runs.
        ProfileEntry offline;
        if (FindSignedInOfflineProfile(m_openItemsProfiles, &offline) &&
            std::find(m_declinedActivations.begin(), m_declinedActivations.end(), offline.info.offlineXuid) ==
                m_declinedActivations.end())
        {
            m_signedInOffline = offline;
            m_signedInFromProfiles = false;
            m_optionIndex = 0;
            m_overlay = kOverlayConfirmSignedInActivate;
        }
        m_openItemsProfiles.clear();
    }

    void ContinueScanProfiles(bool showingOverlay)
    {
        u32 budget = showingOverlay ? kWorkSliceMs : kWorkingDelayMs;
        u32 start = NowMs();
        while (!m_scanProfiles.Finished() && NowMs() - start < budget)
            m_scanProfiles.Step();
        if (m_scanProfiles.Finished())
        {
            m_scanProfiles.TakeProfiles(&m_profiles);
            m_scanProfiles = ScanProfilesJob();
            if (m_profileIndex >= (int)m_profiles.size())
                m_profileIndex = 0;
            m_profileScroll = 0;
            m_screenId = kScreenProfiles;
            return;
        }
        m_workText = m_workBaseText;
        m_work = kWorkScanProfiles;
        m_overlay = kOverlayWorking;
        if (!showingOverlay)
            m_workShown = false;
    }

    // Loads one tile's details (full check, preview, license) and scales its
    // preview to tile size, once. True if there was anything to do.
    bool LoadTile(int tile)
    {
        if (tile < 0 || tile >= Tiles())
            return false;
        int idx = m_visibleItems[tile];
        Item& item = m_listing.items[idx];
        bool work = !item.detailsLoaded;
        LoadItemDetails(&item, m_licensees, m_drives);
        if (m_tileImages[idx].empty() && !item.icon.empty())
        {
            Canvas::ScaleImage(&item.icon[0], kIconSize, kIconSize, kTileImage, kTileImage, &m_tileImages[idx]);
            work = true;
        }
        return work;
    }

public:
    // Keeps the screen as it is now (the last frame drawn, without the
    // "Working..." that follows) and saves it as a PNG next to the app.
    void TakeScreenshot()
    {
        if (m_overlay == kOverlayWorking || m_work != kWorkNone)
            return;
        m_screen.canvas().SaveTo(&m_screenshot);
        StartWork(kWorkScreenshot, "Saving screenshot...");
        m_dirty = true;
    }

    // Loads the details of the tiles on screen and the row below, for at most
    // about 30 ms per frame so input stays responsive.
    void LoadVisibleDetails()
    {
        if (m_screenId != kScreenItems || m_overlay == kOverlayWorking || m_work != kWorkNone)
            return;
        int rows = ListRows();
        int viewTop = m_scroll;
        int viewBottom = m_scroll + (kViewBottom - kListTop) + kTileHeight;
        u32 start = NowMs();
        for (int tile = 0; tile < Tiles(); tile++)
        {
            int x, y, w, h;
            ElementRect(rows + tile, &x, &y, &w, &h);
            if (y + h < viewTop || y > viewBottom)
                continue;
            if (LoadTile(tile))
                m_dirty = true;
            if (NowMs() - start > 30)
                break;
        }
    }

private:
    void ApplyListing(ItemListing* listing)
    {
        m_listing.folders.swap(listing->folders);
        m_listing.items.swap(listing->items);
        m_tileImages.assign(m_listing.items.size(), std::vector<u32>());
        RebuildVisibleItems();
    }

    void RescanFolder()
    {
        // Headers only; previews come with LoadVisibleDetails.
        ItemListing listing = ScanItemFolder(m_folder, m_drives);
        ApplyListing(&listing);
    }

    void StartFolderScan(PendingNav nav, const std::string& folder, int selected, int scroll, bool fromResults,
                         const std::string& text)
    {
        m_pendingNav = nav;
        m_pendingFolder = folder;
        m_pendingSelected = selected;
        m_pendingScroll = scroll;
        m_pendingFromResults = fromResults;
        m_scanFolder.Start(folder, m_drives);
        StartDelayedWork(kWorkScanItems, text);
    }

    void ContinueScanFolder(bool showingOverlay)
    {
        u32 budget = showingOverlay ? kWorkSliceMs : kWorkingDelayMs;
        u32 start = NowMs();
        while (!m_scanFolder.Finished() && NowMs() - start < budget)
            m_scanFolder.Step();
        if (m_scanFolder.Finished())
        {
            FinishScanFolder();
            return;
        }
        if (m_scanFolder.Files() > 0)
        {
            char progress[128];
            snprintf(progress, sizeof progress, "%s (%d / %d)", m_workBaseText.c_str(), m_scanFolder.Done(),
                     m_scanFolder.Files());
            m_workText = progress;
        }
        else
            m_workText = m_workBaseText;
        m_work = kWorkScanItems;
        m_overlay = kOverlayWorking;
        if (!showingOverlay)
            m_workShown = false;
    }

    void FinishScanFolder()
    {
        if (m_pendingNav == kNavOpen)
        {
            ItemPosition position = { m_folder, m_selected, m_scroll, m_pendingFromResults };
            if (m_pendingFromResults)
                m_positions.clear();
            m_positions.push_back(position);
        }
        else if (m_pendingNav == kNavBack && !m_positions.empty())
            m_positions.pop_back();
        else if (m_pendingNav == kNavRestoreSearch)
            m_positions = m_searchOriginPositions;

        m_folder = m_pendingFolder;
        m_selected = m_pendingSelected;
        m_scroll = m_pendingScroll;
        m_screenId = kScreenItems;
        ItemListing listing;
        m_scanFolder.TakeListing(&listing);
        m_scanFolder = ScanFolderJob();
        ApplyListing(&listing);
        if (!m_pendingSelectPath.empty())
        {
            SelectItemByPath(m_pendingSelectPath);
            m_pendingSelectPath.clear();
        }
    }

    void OpenFolder(const std::string& folder, bool fromResults)
    {
        StartFolderScan(kNavOpen, folder, 0, 0, fromResults, "Reading " + FolderName(folder) + "...");
    }

    void MoveInItems(u16 pressed)
    {
        int rows = ListRows();
        int tiles = Tiles();
        int total = rows + tiles;
        if (total == 0)
            return;
        bool inGrid = m_selected >= rows;
        int tile = m_selected - rows;
        if (pressed & kButtonUp)
        {
            if (!inGrid)
                m_selected = m_selected > 0 ? m_selected - 1 : 0;
            else if (tile >= kTileColumns)
                m_selected -= kTileColumns;
            else if (rows > 0)
                m_selected = rows - 1;
        }
        if (pressed & kButtonDown)
        {
            if (!inGrid)
                m_selected = m_selected < total - 1 ? m_selected + 1 : m_selected;
            else if (tile + kTileColumns < tiles)
                m_selected += kTileColumns;
            else if (tile / kTileColumns < (tiles - 1) / kTileColumns)
                m_selected = total - 1;   // the last row is shorter
        }
        if ((pressed & kButtonLeft) && inGrid && tile > 0)
            m_selected--;
        if ((pressed & kButtonRight) && inGrid && tile < tiles - 1)
            m_selected++;
        int page = inGrid ? 2 * kTileColumns : 5;
        if (pressed & kButtonLB)
            m_selected = m_selected - page > 0 ? m_selected - page : 0;
        if (pressed & kButtonRB)
            m_selected = m_selected + page < total ? m_selected + page : total - 1;
        ScrollToSelected();
    }

    void HandleItems(u16 pressed)
    {
        if (pressed & kButtonB)
        {
            if (m_positions.empty())
            {
                m_screenId = kScreenMenu;
                m_toastUntil = 0;
                return;
            }
            ItemPosition back = m_positions.back();
            if (back.toResults)
            {
                m_positions.pop_back();
                m_screenId = kScreenSearchResults;
                return;
            }
            StartFolderScan(kNavBack, back.folder, back.selected, back.scroll, false, "Reading the folder...");
            return;
        }
        if (pressed & kButtonY)
        {
            StartSearch();
            return;
        }
        if (pressed & kButtonX)
        {
            if (CanUnlockAll())
            {
                m_optionIndex = DriveRows();   // on "Unlock all", below the drive
                m_overlay = kOverlayAddAllActions;
            }
            return;
        }
        if ((pressed & kButtonStart) && !m_listing.items.empty())
        {
            m_optionIndex = 0;
            m_overlay = kOverlayFilter;
            return;
        }
        MoveInItems(pressed);
        if (!(pressed & kButtonA) || ListRows() + Tiles() == 0)
            return;

        int rows = ListRows();
        if (m_selected < rows)
        {
            const std::string& name = m_listing.folders[m_selected];
            OpenFolder(m_folder.empty() ? name : m_folder + "\\" + name, false);
        }
        else
        {
            LoadTile(m_selected - rows);   // in case it wasn't on screen long enough
            if (!SelectedItem()->error.empty())
                ShowMessage(SelectedItem()->name,
                            std::vector<std::string>(1, "Can't be unlocked: " + SelectedItem()->error));
            else
            {
                m_optionIndex = DriveRows();
                m_overlay = kOverlayItemActions;
            }
        }
    }

    // A product card: the preview on a muted spotlight, the unlocked mark, the
    // body type badge, the name.
    void DrawTile(Canvas& c, int x, int y, const Item& item, bool selected, int index)
    {
        int cardX = x + 10;
        int cardW = kTileWidth - 20;
        int top = DrawCard(c, cardX, y + 6, cardW, kTileHeight - 12, 18, selected, true,
                           selected ? kColorCardPicked : kColorCard);
        int imageX = x + (kTileWidth - kTileImage) / 2;
        int imageY = top + 6;
        if (item.error.empty())
            c.FillCircle(imageX + kTileImage / 2, imageY + kTileImage / 2, kTileImage / 2 - 6, kPastels[index % 5]);
        DrawItemImage(c, imageX, imageY, kTileImage, item, m_tileImages[index]);
        if (item.error.empty() && item.installed)
            DrawUnlockedMark(c, cardX + 8, top + 8);
        if (item.error.empty())
            DrawBodyBadge(c, cardX + cardW - 8 - 34, top + 8, item.body);
        u32 color = !item.error.empty() ? kColorBad : kColorText;
        DrawTextCenteredAt(c, x + kTileWidth / 2, imageY + kTileImage + 2, item.name, color, cardW - 20);
    }

    // A list row's card, with a ">" when it opens something.
    void DrawRowCard(Canvas& c, int x, int y, int w, bool selected, bool chevron, u32 fill = kColorCard)
    {
        DrawCard(c, x, y - 4, w, kRowHeight - 8, 18, selected, false, selected && fill == kColorCard ? kColorCardPicked : fill);
        if (chevron)
            DrawBoldText(c, x + w - 44, y + 14, ">", selected ? kColorGreen : kColorDim);
    }

    void DrawItems(Canvas& c)
    {
        std::string subtitle = m_folder.empty() ? "Unlock Items" : m_folder;
        if (FilterActive() && !m_listing.items.empty())
            subtitle += " [" + FilterSummary() + "]";
        DrawHeader(c, subtitle);
        int rows = ListRows();
        int total = rows + Tiles();
        if (total == 0 && m_overlay != kOverlayWorking)
        {
            if (!m_listing.items.empty() && FilterActive())
            {
                c.DrawText(kMarginX, kListTop, "No items match the current filter.", kColorText);
                c.DrawText(kMarginX, kListTop + 48, "Press START to change the filter.", kColorDim);
            }
            else if (m_folder.empty())
            {
                c.DrawText(kMarginX, kListTop, "No avatar items found.", kColorText);
                c.DrawText(kMarginX, kListTop + 48, "Copy item packages (or folders of them) to the", kColorDim);
                c.DrawText(kMarginX, kListTop + 88, "AvatarItems folder next to AvatarThriftStore.xex.", kColorDim);
            }
            else
                c.DrawText(kMarginX, kListTop, "This folder is empty.", kColorText);
        }

        c.SetClip(0, kListTop - 12, c.Width(), kViewBottom - kListTop + 12);
        int textX = kMarginX + 64 + 24;
        int textW = c.Width() - kMarginX - 72 - textX;
        for (int i = 0; i < total; i++)
        {
            int x, y, w, h;
            ElementRect(i, &x, &y, &w, &h);
            y += kListTop - m_scroll;
            if (y + h < kListTop - 12 || y > kViewBottom)
                continue;
            if (i >= rows)
            {
                int idx = m_visibleItems[i - rows];
                DrawTile(c, x, y, m_listing.items[idx], i == m_selected, idx);
                continue;
            }
            const std::string& name = m_listing.folders[i];
            DrawRowCard(c, x, y, w, i == m_selected, true);
            DrawFolderIcon(c, kMarginX, y, name);
            c.DrawText(textX, y + 14, name, kColorText, 1, textW);
        }
        c.ResetClip();
        DrawScrollBar(c, ContentHeight(), m_scroll);

        // The selected item's full name, which a tile can't fit, and its state
        // when it is unlocked or can't be unlocked (others just show the name).
        if (const Item* item = SelectedItem())
        {
            int nameEnd = c.Width() - kMarginX;
            if (!item->error.empty() || item->installed)
            {
                std::string state = !item->error.empty() ? item->error : "Unlocked";
                int stateW = Canvas::TextWidth(state) + 40;
                int maxW = (c.Width() - 2 * kMarginX) / 2;
                stateW = stateW < maxW ? stateW : maxW;
                int stateX = c.Width() - kMarginX - stateW;
                c.FillRoundRect(stateX, kInfoY - 4, stateW, 40, 20, !item->error.empty() ? kColorBad : kColorGreen);
                c.DrawText(stateX + 20, kInfoY, state, kColorWhite, 1, stateW - 40);
                nameEnd = stateX - 32;
            }
            DrawBoldText(c, kMarginX, kInfoY, item->name, kColorText, 1, nameEnd - kMarginX);
        }

        bool onFolder = m_selected < ListRows();
        bool hasItems = !m_listing.items.empty();
        std::string hints = std::string(onFolder ? "A open" : "A unlock") + "   B " + (m_positions.empty() ? "back" : "up");
        if (CanUnlockAll())
            hints += hasItems ? "   X all" : "   X unlock all";
        hints += "   Y search";
        if (hasItems)
            hints += "   START filter";
        hints += "   LB/RB page";
        DrawFooter(c, hints);
    }

    // The unlock dialogs start with a row that picks the drive, when there's
    // more than one (the hard disk and a USB stick).
    int DriveRows() const { return m_drives.size() > 1 ? 1 : 0; }

    std::string DriveOption() const { return "Unlock on:  < " + m_drives[m_driveIndex].name + " >"; }

    // "Unlocked", or "Unlocked on USB 1" when there was a choice.
    std::string UnlockedTitle() const
    {
        return DriveRows() ? "Unlocked on " + m_drives[m_driveIndex].name : std::string("Unlocked");
    }

    void Install()
    {
        int idx = SelectedItemIndex();
        if (idx < 0)
            return;
        Item& installedItem = m_listing.items[idx];
        std::string name = installedItem.name;
        std::vector<u32> icon = installedItem.icon;
        std::string error;
        const Drive& drive = m_drives[m_driveIndex];
        if (!InstallItemFile(installedItem.path, m_licensees, drive, &error))
        {
            ShowMessage("Not unlocked", std::vector<std::string>(1, name + ": " + error));
            return;
        }
        // Only this tile changed; a large folder isn't read again for it.
        installedItem.installed = true;
        if (std::find(installedItem.installedOn.begin(), installedItem.installedOn.end(), drive.name) ==
            installedItem.installedOn.end())
            installedItem.installedOn.push_back(drive.name);
        if (m_statusFilter != kStatusFilterAll)
            RebuildVisibleItems();
        ShowToast(UnlockedTitle(), name, icon);
    }

    void Uninstall()
    {
        int idx = SelectedItemIndex();
        if (idx < 0)
            return;
        Item& item = m_listing.items[idx];
        std::string name = item.name;
        std::vector<u32> icon = item.icon;
        std::vector<std::string> remaining;
        std::string lastError;
        for (size_t i = 0; i < item.installedOn.size(); i++)
        {
            const std::string& driveName = item.installedOn[i];
            bool removed = true;
            for (size_t d = 0; d < m_drives.size(); d++)
            {
                if (m_drives[d].name != driveName)
                    continue;
                std::string error;
                if (!UninstallItemFile(item.installedName, m_drives[d], &error))
                {
                    removed = false;
                    lastError = error;
                }
                break;
            }
            if (!removed)
                remaining.push_back(driveName);
        }
        item.installedOn.swap(remaining);
        item.installed = !item.installedOn.empty();
        if (m_statusFilter != kStatusFilterAll)
            RebuildVisibleItems();
        if (!lastError.empty())
        {
            ShowMessage("Not removed", std::vector<std::string>(1, name + ": " + lastError));
            return;
        }
        ShowToast("Removed", name, icon);
    }

    // "Unlock all" runs a slice per frame (ContinueInstallAll), so the progress
    // shows and B can stop it between items.
    void StartInstallAll()
    {
        m_installAll.Start(m_folder, m_licensees, m_drives[m_driveIndex]);
        m_stopInstallAll = false;
        StartWork(kWorkInstallAll, "Finding items...");
        m_workHint = "Press B to stop";
    }

    void ContinueInstallAll()
    {
        u32 start = NowMs();
        while (!m_installAll.Finished() && !m_stopInstallAll && NowMs() - start < kWorkSliceMs)
            m_installAll.Step();
        if (m_installAll.Finished() || m_stopInstallAll)
        {
            FinishInstallAll();
            return;
        }
        // More to do: stays the pending work, with the progress shown.
        char progress[96];
        if (m_installAll.Listing())
            snprintf(progress, sizeof progress, "Finding items... %d files", m_installAll.Files());
        else
            snprintf(progress, sizeof progress, "Unlocking %d / %d on %s", m_installAll.Done() + 1,
                     m_installAll.Files(), m_drives[m_driveIndex].name.c_str());
        m_workText = progress;
        m_work = kWorkInstallAll;
        m_overlay = kOverlayWorking;
    }

    void FinishInstallAll()
    {
        InstallAllResult result = m_installAll.Result();
        bool stopped = !m_installAll.Finished();
        bool listing = m_installAll.Listing();
        int notDone = m_installAll.Files() - m_installAll.Done();
        xsdk_log_write("unlock all: %s, %d unlocked, %d failed", stopped ? "stopped" : "done", result.installed,
                       result.failed);
        m_installAll = InstallAllJob();     // frees the file list
        m_stopInstallAll = false;
        RescanFolder();
        char summary[96];
        if (!stopped && result.failed == 0)
        {
            snprintf(summary, sizeof summary, "%d item%s", result.installed, result.installed == 1 ? "" : "s");
            ShowToast(UnlockedTitle(), summary, std::vector<u32>());
            return;
        }
        snprintf(summary, sizeof summary, "%d unlocked, %d failed.", result.installed, result.failed);
        std::vector<std::string> lines(1, summary);
        if (stopped && listing)
            lines.push_back("Stopped while finding the items.");
        else if (stopped)
        {
            snprintf(summary, sizeof summary, "Stopped with %d file%s left.", notDone, notDone == 1 ? "" : "s");
            lines.push_back(summary);
        }
        for (size_t i = 0; i < result.errors.size(); i++)
            lines.push_back(result.errors[i]);
        if (result.failed > (int)result.errors.size())
            lines.push_back("...");
        ShowMessage(stopped ? "Stopped" : "Partly done", lines);
    }

    // --- search

    void StartSearch()
    {
        if (m_screenId == kScreenItems)
        {
            ItemPosition origin = { m_folder, m_selected, m_scroll, false };
            m_searchOrigin = origin;
            m_searchOriginPositions = m_positions;
            m_searchOriginItems.clear();
            m_searchOriginItems.reserve(m_listing.items.size());
            for (size_t i = 0; i < m_listing.items.size(); i++)
            {
                const Item& it = m_listing.items[i];
                SearchItemMatch m = { it.name, it.path, it.body, it.installed };
                m_searchOriginItems.push_back(m);
            }
        }
        if (m_folderIndexBuilt)
            OpenKeyboard();
        else
        {
            m_indexFolders.Start();
            StartDelayedWork(kWorkIndexFolders, "Indexing folders...");
        }
    }

    void ContinueIndexFolders(bool showingOverlay)
    {
        u32 budget = showingOverlay ? kWorkSliceMs : kWorkingDelayMs;
        u32 start = NowMs();
        while (!m_indexFolders.Finished() && NowMs() - start < budget)
            m_indexFolders.Step();
        if (m_indexFolders.Finished())
        {
            m_indexFolders.TakeIndex(&m_folderIndex);
            m_indexFolders = IndexFoldersJob();
            m_folderIndexBuilt = true;
            OpenKeyboard();
            return;
        }
        char progress[128];
        snprintf(progress, sizeof progress, "%s (%d found)", m_workBaseText.c_str(), m_indexFolders.Found());
        m_workText = progress;
        m_work = kWorkIndexFolders;
        m_overlay = kOverlayWorking;
        if (!showingOverlay)
            m_workShown = false;
    }

    void UpdateSearchMatches()
    {
        m_matches = SearchFolders(m_folderIndex, m_query);
        m_itemMatches.clear();
        if (m_query.empty() || m_searchOriginItems.empty())
            return;
        // Build temporary Item list with names only to reuse SearchItems.
        std::vector<Item> stub(m_searchOriginItems.size());
        for (size_t i = 0; i < m_searchOriginItems.size(); i++)
            stub[i].name = m_searchOriginItems[i].name;
        std::vector<int> indices = SearchItems(stub, m_query);
        m_itemMatches.reserve(indices.size());
        for (size_t i = 0; i < indices.size(); i++)
            m_itemMatches.push_back(m_searchOriginItems[indices[i]]);
    }

    int TotalSearchMatches() const { return (int)m_matches.size() + (int)m_itemMatches.size(); }

    void OpenKeyboard()
    {
        m_keyRow = 0;
        m_keyColumn = 0;
        UpdateSearchMatches();
        m_overlay = kOverlayKeyboard;
    }

    void SetQuery(const std::string& query)
    {
        m_query = query;
        UpdateSearchMatches();
    }

    void ShowResults()
    {
        m_overlay = kOverlayNone;
        m_screenId = kScreenSearchResults;
        m_resultIndex = 0;
        m_resultScroll = 0;
    }

    void HandleKeyboard(u16 pressed)
    {
        bool actionRow = m_keyRow == 3;
        if (pressed & kButtonUp)
        {
            if (actionRow)
                m_keyColumn = m_keyColumn * kKeyColumns / kKeyActionCount + 1;
            m_keyRow = m_keyRow > 0 ? m_keyRow - 1 : 3;
            if (m_keyRow == 3)
                m_keyColumn = m_keyColumn * kKeyActionCount / kKeyColumns;
        }
        else if (pressed & kButtonDown)
        {
            if (actionRow)
                m_keyColumn = m_keyColumn * kKeyColumns / kKeyActionCount + 1;
            m_keyRow = (m_keyRow + 1) % 4;
            if (m_keyRow == 3)
                m_keyColumn = m_keyColumn * kKeyActionCount / kKeyColumns;
        }
        int columns = m_keyRow == 3 ? kKeyActionCount : kKeyColumns;
        if (pressed & kButtonLeft)
            m_keyColumn = (m_keyColumn + columns - 1) % columns;
        if (pressed & kButtonRight)
            m_keyColumn = (m_keyColumn + 1) % columns;

        if (pressed & kButtonB)
        {
            m_overlay = kOverlayNone;
            return;
        }
        if (pressed & kButtonX)
            SetQuery(m_query.empty() ? m_query : m_query.substr(0, m_query.size() - 1));
        if ((pressed & kButtonY) && m_query.size() < kMaxQuery)
            SetQuery(m_query + " ");
        if ((pressed & kButtonStart) && TotalSearchMatches() > 0)
        {
            ShowResults();
            return;
        }
        if (!(pressed & kButtonA))
            return;
        if (m_keyRow < 3)
        {
            if (m_query.size() < kMaxQuery)
                SetQuery(m_query + (char)tolower((unsigned char)kKeyRows[m_keyRow][m_keyColumn]));
            return;
        }
        switch (m_keyColumn)
        {
        case 0:
            if (m_query.size() < kMaxQuery)
                SetQuery(m_query + " ");
            break;
        case 1:
            SetQuery(m_query.empty() ? m_query : m_query.substr(0, m_query.size() - 1));
            break;
        case 2:
            SetQuery("");
            break;
        default:
            if (TotalSearchMatches() > 0)
                ShowResults();
            break;
        }
    }

    void DrawKey(Canvas& c, int x, int y, int w, const std::string& label, bool selected)
    {
        c.FillRoundRect(x, y + 3, w, 52, 14, 0x40000000);
        c.FillRoundRect(x, y, w, 52, 14, selected ? kColorGreen : kColorKey);
        if (selected)
        {
            int width = Canvas::TextWidth(label) < w - 8 ? Canvas::TextWidth(label) : w - 8;
            DrawBoldText(c, x + w / 2 - width / 2, y + 10, label, kColorWhite, 1, w - 8);
        }
        else
            DrawTextCenteredAt(c, x + w / 2, y + 10, label, kColorText, w - 8);
    }

    void DrawKeyboard(Canvas& c)
    {
        int w = 1000;
        int h = 500;
        int x = (c.Width() - w) / 2;
        int y = (c.Height() - h) / 2 + 8;
        c.FillRect(0, 0, c.Width(), c.Height(), kColorShade);
        DrawCard(c, x, y, w, h, 24, false, false);
        c.FillRoundRect(x, y, w, 64, 24, kColorGreen);
        c.FillRect(x, y + 40, w, 24, kColorGreen);
        DrawBoldText(c, x + 32, y + 16, m_searchOriginItems.empty() ? "Search folders" : "Search folders & items", kColorWhite);
        y += 12;

        // The query, with a cursor.
        c.FillRoundRect(x + 32, y + 64, w - 64, 52, 26, kColorKey);
        c.DrawText(x + 56, y + 74, m_query + "_", kColorText, 1, w - 112);

        // How many folders/items match, and the first few.
        int totalFound = TotalSearchMatches();
        char count[64];
        if (m_query.empty())
        {
            if (m_searchOriginItems.empty())
                snprintf(count, sizeof count, "%d folders", (int)m_folderIndex.size());
            else
                snprintf(count, sizeof count, "%d folders, %d items", (int)m_folderIndex.size(),
                         (int)m_searchOriginItems.size());
        }
        else
            snprintf(count, sizeof count, "%d found", totalFound);
        c.DrawText(x + 32, y + 128, count, totalFound == 0 && !m_query.empty() ? kColorWarn : kColorDim);
        std::string preview;
        int shown = 0;
        for (size_t i = 0; i < m_matches.size() && shown < 3; i++, shown++)
            preview += (shown ? ", " : "") + FolderName(m_matches[i]);
        for (size_t i = 0; i < m_itemMatches.size() && shown < 3; i++, shown++)
            preview += (shown ? ", " : "") + m_itemMatches[i].name;
        int previewX = x + 48 + Canvas::TextWidth(count);
        c.DrawText(previewX, y + 128, preview, kColorText, 1, x + w - 32 - previewX);

        int keyW = 68;
        int keysX = x + (w - kKeyColumns * keyW) / 2;
        for (int row = 0; row < 3; row++)
            for (int col = 0; col < kKeyColumns; col++)
                DrawKey(c, keysX + col * keyW + 2, y + 184 + row * 60, keyW - 4, std::string(1, kKeyRows[row][col]),
                        m_keyRow == row && m_keyColumn == col);
        int actionW = kKeyColumns * keyW / kKeyActionCount;
        for (int i = 0; i < kKeyActionCount; i++)
            DrawKey(c, keysX + i * actionW + 2, y + 184 + 3 * 60, actionW - 4, kKeyActions[i],
                    m_keyRow == 3 && m_keyColumn == i);

        DrawHints(c, x + 32, y + h - 72, "A type   X delete   Y space   START results   B close");
    }

    void HandleResults(u16 pressed)
    {
        if (pressed & kButtonB)
        {
            StartFolderScan(kNavRestoreSearch, m_searchOrigin.folder, m_searchOrigin.selected, m_searchOrigin.scroll,
                            false, "Reading the folder...");
            return;
        }
        if (pressed & kButtonY)
        {
            StartSearch();
            return;
        }
        int count = TotalSearchMatches();
        if (count == 0)
            return;
        int visible = (kViewBottom - kListTop) / kRowHeight;
        if (pressed & kButtonUp)
            m_resultIndex = (m_resultIndex + count - 1) % count;
        if (pressed & kButtonDown)
            m_resultIndex = (m_resultIndex + 1) % count;
        if (pressed & kButtonLB)
            m_resultIndex = m_resultIndex - visible > 0 ? m_resultIndex - visible : 0;
        if (pressed & kButtonRB)
            m_resultIndex = m_resultIndex + visible < count ? m_resultIndex + visible : count - 1;
        m_resultScroll = ScrollToShow(m_resultIndex * kRowHeight, kRowHeight, m_resultScroll, visible * kRowHeight);
        if (pressed & kButtonA)
        {
            if (m_resultIndex < (int)m_matches.size())
                OpenFolder(m_matches[m_resultIndex], true);
            else
            {
                const SearchItemMatch& item = m_itemMatches[m_resultIndex - (int)m_matches.size()];
                if (m_folder == m_searchOrigin.folder)
                {
                    m_positions = m_searchOriginPositions;
                    m_screenId = kScreenItems;
                    SelectItemByPath(item.path);
                }
                else
                {
                    m_pendingSelectPath = item.path;
                    StartFolderScan(kNavRestoreSearch, m_searchOrigin.folder, 0, 0, false, "Reading the folder...");
                }
            }
        }
    }

    void DrawResults(Canvas& c)
    {
        DrawHeader(c, "Search: " + m_query);
        int textX = kMarginX + 64 + 24;
        int textW = c.Width() - kMarginX - 72 - textX;
        int folderCount = (int)m_matches.size();
        int total = TotalSearchMatches();
        c.SetClip(0, kListTop - 12, c.Width(), kViewBottom - kListTop + 12);
        for (int i = 0; i < total; i++)
        {
            int y = kListTop + i * kRowHeight - m_resultScroll;
            if (y + kRowHeight < kListTop - 12 || y > kViewBottom)
                continue;
            DrawRowCard(c, kMarginX - 16, y, c.Width() - 2 * kMarginX + 32, i == m_resultIndex, true);
            if (i < folderCount)
            {
                const std::string& path = m_matches[i];
                DrawFolderIcon(c, kMarginX, y, FolderName(path));
                size_t slash = path.rfind('\\');
                DrawBoldText(c, textX, y - 2, FolderName(path), kColorText, 1, textW);
                c.DrawText(textX, y + 32, "in AvatarItems" + (slash == std::string::npos ? "" : "\\" + path.substr(0, slash)),
                           kColorDim, 1, textW);
            }
            else
            {
                const SearchItemMatch& item = m_itemMatches[i - folderCount];
                c.FillCircle(kMarginX + 32, y + 31, 28, kBrights[NameHash(item.name) % 5]);
                const char* badge = item.body == kAvatarBodyMale ? "M" : item.body == kAvatarBodyFemale ? "F" : "*";
                DrawBoldText(c, kMarginX + 24, y + 15, badge, kColorWhite);
                DrawBoldText(c, textX, y - 2, item.name, kColorText, 1, textW);
                std::string where = "Item in " + (m_searchOrigin.folder.empty() ? std::string("AvatarItems") : m_searchOrigin.folder);
                if (item.installed)
                    where += " - Unlocked";
                c.DrawText(textX, y + 32, where, kColorDim, 1, textW);
            }
        }
        c.ResetClip();
        DrawScrollBar(c, total * kRowHeight, m_resultScroll);
        char count[64];
        if (m_itemMatches.empty())
            snprintf(count, sizeof count, "%d folders found", folderCount);
        else if (folderCount == 0)
            snprintf(count, sizeof count, "%d items found", (int)m_itemMatches.size());
        else
            snprintf(count, sizeof count, "%d folders, %d items", folderCount, (int)m_itemMatches.size());
        c.DrawText(c.Width() - kMarginX - Canvas::TextWidth(count), kInfoY, count, kColorDim);
        DrawFooter(c, "A open   B back   Y search again   LB/RB page");
    }

    // --- profiles

    static std::string StateText(const ProfileEntry& p, u32* color)
    {
        if (!p.error.empty())
        {
            *color = kColorBad;
            return "Unreadable: " + p.error;
        }
        if (p.info.kind == kProfileActivated)
        {
            *color = kColorGood;
            return "Activated - ready for items";
        }
        if (p.info.kind == kProfileLive)
        {
            *color = kColorDim;
            if (p.info.onlineXuid)
            {
                *color = kColorGood;
                return "Xbox Live - ready for items";
            }
            return "Xbox Live profile without an online XUID";
        }
        if (p.signedIn)
        {
            *color = kColorWarn;
            return p.path.empty() ? "Offline - signed in, sign out to activate"
                                  : "Offline - signed in, press A to sign out & activate";
        }
        *color = kColorText;
        return "Offline - press A to activate";
    }

    void HandleProfiles(u16 pressed)
    {
        if (pressed & kButtonB)
        {
            m_screenId = kScreenMenu;
            return;
        }
        int count = (int)m_profiles.size();
        if (count == 0)
            return;
        if (pressed & kButtonX)
        {
            m_optionIndex = 0;
            m_overlay = kOverlayConfirmRelicense;
            return;
        }
        int visible = (kViewBottom - kListTop) / kRowHeight;
        if (pressed & kButtonUp)
            m_profileIndex = (m_profileIndex + count - 1) % count;
        if (pressed & kButtonDown)
            m_profileIndex = (m_profileIndex + 1) % count;
        if (pressed & kButtonLB)
            m_profileIndex = m_profileIndex - visible > 0 ? m_profileIndex - visible : 0;
        if (pressed & kButtonRB)
            m_profileIndex = m_profileIndex + visible < count ? m_profileIndex + visible : count - 1;
        m_profileScroll = ScrollToShow(m_profileIndex * kRowHeight, kRowHeight, m_profileScroll, visible * kRowHeight);
        const ProfileEntry& p = m_profiles[m_profileIndex];
        if ((pressed & kButtonY) && !p.latestBackup.empty() && !p.path.empty())
        {
            m_optionIndex = 0;
            m_overlay = kOverlayConfirmRestore;
            return;
        }
        if (!(pressed & kButtonA))
            return;
        u32 color;
        if (p.error.empty() && p.info.kind == kProfileOffline && !p.signedIn)
        {
            m_optionIndex = 0;
            m_overlay = kOverlayConfirmActivate;
        }
        else if (p.error.empty() && p.info.kind == kProfileOffline && p.signedIn && !p.path.empty())
        {
            m_signedInOffline = p;
            m_signedInFromProfiles = true;
            m_optionIndex = 0;
            m_overlay = kOverlayConfirmSignedInActivate;
        }
        else
            ShowMessage(p.info.gamertag, std::vector<std::string>(1, StateText(p, &color)));
    }

    void DrawProfiles(Canvas& c)
    {
        DrawHeader(c, "Profiles");
        if (m_profiles.empty() && m_overlay != kOverlayWorking)
            c.DrawText(kMarginX, kListTop, "No profiles found on the hard disk or USB storage.", kColorText);
        c.SetClip(0, kListTop - 12, c.Width(), kViewBottom - kListTop + 12);
        int textX = kMarginX + 64 + 24;
        for (int i = 0; i < (int)m_profiles.size(); i++)
        {
            int y = kListTop + i * kRowHeight - m_profileScroll;
            if (y + kRowHeight < kListTop - 12 || y > kViewBottom)
                continue;
            const ProfileEntry& p = m_profiles[i];
            DrawRowCard(c, kMarginX - 16, y, c.Width() - 2 * kMarginX + 32, i == m_profileIndex, false);
            // A round "gamerpic" with the gamertag's first letter.
            c.FillCircle(kMarginX + 32, y + 31, 30, kBrights[NameHash(p.info.gamertag) % 5]);
            std::string initial(1, p.info.gamertag.empty() ? '?' : (char)toupper((unsigned char)p.info.gamertag[0]));
            DrawBoldText(c, kMarginX + 24, y + 15, initial, kColorWhite);
            int driveW = Canvas::TextWidth(p.drive) + 32;
            int driveX = c.Width() - kMarginX - driveW;
            c.FillRoundRect(driveX, y + 12, driveW, 38, 19, kColorKey);
            c.DrawText(driveX + 16, y + 15, p.drive, kColorDim);
            DrawBoldText(c, textX, y - 2, p.info.gamertag, kColorText, 1, driveX - 24 - textX);
            // Its XUID next to the gamertag: the online one once it has one,
            // else the offline one the profile is named after.
            if (p.error.empty())
            {
                char xuid[48];
                if (p.info.onlineXuid)
                    snprintf(xuid, sizeof xuid, "XUID: %016llX", (unsigned long long)p.info.onlineXuid);
                else
                    snprintf(xuid, sizeof xuid, "Offline XUID: %016llX", (unsigned long long)p.info.offlineXuid);
                int xuidX = textX + Canvas::TextWidth(p.info.gamertag) + 32;
                c.DrawText(xuidX, y - 2, xuid, kColorDim, 1, driveX - 24 - xuidX);
            }
            u32 color;
            std::string state = StateText(p, &color);
            c.DrawText(textX, y + 30, state, color, 1, driveX - 24 - textX);
        }
        c.ResetClip();
        int contentHeight = (int)m_profiles.size() * kRowHeight;
        DrawScrollBar(c, contentHeight, m_profileScroll);
        std::string hints = "A activate   B back";
        if (!m_profiles.empty())
            hints += "   X re-license";
        if (m_profileIndex < (int)m_profiles.size() && !m_profiles[m_profileIndex].latestBackup.empty() &&
            !m_profiles[m_profileIndex].path.empty())
            hints += "   Y restore";
        if (contentHeight > kViewBottom - kListTop)
            hints += "   LB/RB page";
        DrawFooter(c, hints);
    }

    // `signedOut`: the app signed the profile out for this, so the message
    // says to sign in again.
    void Activate(ProfileEntry& p, bool signedOut, bool repairHashes)
    {
        std::string backup;
        std::string error;
        ProfileHashState hashes;
        ActivateResult result = ActivateProfile(p, repairHashes, &hashes, &backup, &error);
        if (result == kActivateNeedsRepair)
        {
            m_repairSignedOut = signedOut;
            m_optionIndex = 0;
            m_overlay = kOverlayConfirmRepair;
            return;
        }
        if (result != kActivated)
        {
            xsdk_log_write("activate %s: %s", p.info.gamertag.c_str(), error.c_str());
            std::vector<std::string> lines(1, p.info.gamertag + ": " + error);
            if (signedOut)
                lines.push_back("It's signed out now; sign in again to use it.");
            ShowMessage("Not activated", lines);
            return;
        }
        xsdk_log_write("activated %s, backup %s", p.info.gamertag.c_str(), backup.c_str());
        p.info.kind = kProfileActivated;
        p.info.onlineXuid = kSharedOnlineXuid;
        p.info.reservedFlags |= kAccountLiveEnabled;
        p.info.signatureValid = true;
        p.signedIn = false;
        p.latestBackup = backup;
        if (signedOut && m_signedInFromProfiles && m_profileIndex < (int)m_profiles.size())
            m_profiles[m_profileIndex] = p;
        std::vector<std::string> lines(1, p.info.gamertag + " is activated.");
        if (hashes.needsRepair)
            lines.push_back("Its hashes were repaired.");
        lines.push_back("Backup: " + ShownPath(backup));
        if (signedOut)
            lines.push_back("Sign in again to wear unlocked items.");
        ShowMessage("Done", lines);
    }

    void RestoreBackup()
    {
        if (m_profileIndex >= (int)m_profiles.size())
            return;
        ProfileEntry& p = m_profiles[m_profileIndex];
        std::string error;
        bool signedOut = p.signedIn;
        if (signedOut && !SignOutProfile(p, &error))
        {
            std::vector<std::string> lines(1, p.info.gamertag + ": " + error);
            lines.push_back("Sign it out in the Guide, then try again.");
            ShowMessage("Not restored", lines);
            return;
        }
        if (!RestoreProfileBackup(p, p.latestBackup, &error))
        {
            std::vector<std::string> lines(1, p.info.gamertag + ": " + error);
            if (signedOut)
                lines.push_back("It's signed out now; sign in again to use it.");
            ShowMessage("Not restored", lines);
            return;
        }
        std::vector<u8> data;
        if (ReadWholeFile(p.path, &data) && !data.empty())
        {
            p.error.clear();
            ProfileInspect(&data[0], (u32)data.size(), &p.info, &p.error);
        }
        p.signedIn = false;
        std::vector<std::string> lines(1, p.info.gamertag + " was restored.");
        lines.push_back("From: " + ShownPath(p.latestBackup));
        if (signedOut)
            lines.push_back("Sign in again to use it.");
        ShowMessage("Done", lines);
    }

    void StartRelicenseAll()
    {
        m_relicense.Start(ItemLicensees(m_profiles), AvailableDrives());
        m_stopRelicense = false;
        StartWork(kWorkRelicenseAll, "Finding installed items...");
        m_workHint = "Press B to stop";
    }

    void ContinueRelicenseAll()
    {
        u32 start = NowMs();
        while (!m_relicense.Finished() && !m_stopRelicense && NowMs() - start < kWorkSliceMs)
            m_relicense.Step();
        if (m_relicense.Finished() || m_stopRelicense)
        {
            FinishRelicenseAll();
            return;
        }
        char progress[96];
        if (m_relicense.Listing())
            snprintf(progress, sizeof progress, "Finding installed items... %d", m_relicense.Files());
        else
            snprintf(progress, sizeof progress, "Re-licensing %d / %d", m_relicense.Done() + 1, m_relicense.Files());
        m_workText = progress;
        m_work = kWorkRelicenseAll;
        m_overlay = kOverlayWorking;
    }

    void FinishRelicenseAll()
    {
        RelicenseResult result = m_relicense.Result();
        bool stopped = !m_relicense.Finished();
        m_relicense = RelicenseInstalledJob();
        m_stopRelicense = false;
        char summary[96];
        snprintf(summary, sizeof summary, "%d updated, %d already up to date, %d failed.",
                 result.updated, result.skipped, result.failed);
        if (!stopped && result.failed == 0)
        {
            snprintf(summary, sizeof summary, "%d updated, %d up to date", result.updated, result.skipped);
            ShowToast("Re-licensed", summary, std::vector<u32>());
            return;
        }
        std::vector<std::string> lines(1, summary);
        for (size_t i = 0; i < result.errors.size(); i++)
            lines.push_back(result.errors[i]);
        if (result.failed > (int)result.errors.size())
            lines.push_back("...");
        ShowMessage(stopped ? "Stopped" : "Partly done", lines);
    }

    // The profile found signed in when "Unlock Items" opened.
    void SignOutAndActivate()
    {
        ProfileEntry& p = m_signedInOffline;
        std::string error;
        if (!SignOutProfile(p, &error))
        {
            std::vector<std::string> lines(1, p.info.gamertag + ": " + error);
            lines.push_back("Sign it out in the Guide, then activate it");
            lines.push_back("under Activate Offline Profile.");
            ShowMessage("Not activated", lines);
            return;
        }
        Activate(p, true, false);
    }

    // The profile the repair question is about.
    ProfileEntry& RepairProfile()
    {
        return m_repairSignedOut ? m_signedInOffline : m_profiles[m_profileIndex];
    }

    void SaveTakenScreenshot()
    {
        const Canvas& c = m_screen.canvas();
        std::string path;
        bool saved = SaveScreenshot(m_screenshot, c.Width(), c.Height(), &path);
        m_screenshot.clear();
        xsdk_log_write("screenshot: %s %s", saved ? "saved" : "failed", path.c_str());
        if (!saved)
        {
            ShowMessage("Screenshot not saved", std::vector<std::string>(1, "It couldn't be written next to the app."));
            return;
        }
        size_t slash = path.rfind('\\');
        ShowToast("Screenshot saved", slash == std::string::npos ? path : path.substr(slash + 1), std::vector<u32>());
    }

    // --- overlays

    void HandleOverlay(u16 pressed)
    {
        if (m_overlay == kOverlayKeyboard)
        {
            HandleKeyboard(pressed);
            return;
        }
        if (m_overlay == kOverlayMessage)
        {
            if (pressed & (kButtonA | kButtonB))
                m_overlay = kOverlayNone;
            return;
        }
        if (m_overlay == kOverlayConfirmSignedInActivate)
        {
            if (pressed & (kButtonUp | kButtonDown))
                m_optionIndex = 1 - m_optionIndex;
            bool activate = (pressed & kButtonA) && m_optionIndex == 0;
            if (activate)
                StartWork(kWorkSignOutAndActivate, "Signing out and activating " + m_signedInOffline.info.gamertag);
            else if (pressed & (kButtonA | kButtonB))
            {
                // Not asked again for this profile until the app restarts (only from Unlock Items).
                if (!m_signedInFromProfiles)
                    m_declinedActivations.push_back(m_signedInOffline.info.offlineXuid);
                m_overlay = kOverlayNone;
            }
            return;
        }
        if (m_overlay == kOverlayConfirmRestore)
        {
            if (pressed & (kButtonUp | kButtonDown))
                m_optionIndex = 1 - m_optionIndex;
            if ((pressed & kButtonA) && m_optionIndex == 0 && m_profileIndex < (int)m_profiles.size())
                StartWork(kWorkRestoreBackup, "Restoring " + m_profiles[m_profileIndex].info.gamertag + "...");
            else if (pressed & (kButtonA | kButtonB))
                m_overlay = kOverlayNone;
            return;
        }
        if (m_overlay == kOverlayConfirmRelicense)
        {
            if (pressed & (kButtonUp | kButtonDown))
                m_optionIndex = 1 - m_optionIndex;
            if ((pressed & kButtonA) && m_optionIndex == 0)
                StartRelicenseAll();
            else if (pressed & (kButtonA | kButtonB))
                m_overlay = kOverlayNone;
            return;
        }
        if (m_overlay == kOverlayConfirmRepair)
        {
            if (pressed & (kButtonUp | kButtonDown))
                m_optionIndex = 1 - m_optionIndex;
            if ((pressed & kButtonA) && m_optionIndex == 0)
                StartWork(kWorkRepairAndActivate, "Repairing and activating " + RepairProfile().info.gamertag);
            else if (pressed & (kButtonA | kButtonB))
            {
                std::vector<std::string> lines(1, "Nothing was changed.");
                if (m_repairSignedOut)
                    lines.push_back(RepairProfile().info.gamertag + " is signed out; sign in again to use it.");
                ShowMessage("Not activated", lines);
            }
            return;
        }
        if (m_overlay == kOverlayFilter)
        {
            if (pressed & kButtonUp)
                m_optionIndex = (m_optionIndex + 2) % 3;
            if (pressed & kButtonDown)
                m_optionIndex = (m_optionIndex + 1) % 3;
            if (pressed & kButtonB)
            {
                m_overlay = kOverlayNone;
                return;
            }
            if (m_optionIndex == 0 && (pressed & (kButtonLeft | kButtonRight | kButtonA)))
            {
                int dir = (pressed & kButtonLeft) ? 2 : 1;
                m_bodyFilter = (BodyFilter)(((int)m_bodyFilter + dir) % 3);
                RebuildVisibleItems();
            }
            else if (m_optionIndex == 1 && (pressed & (kButtonLeft | kButtonRight | kButtonA)))
            {
                int dir = (pressed & kButtonLeft) ? 2 : 1;
                m_statusFilter = (StatusFilter)(((int)m_statusFilter + dir) % 3);
                RebuildVisibleItems();
            }
            else if (m_optionIndex == 2 && (pressed & kButtonA))
                m_overlay = kOverlayNone;
            return;
        }
        bool installing = m_overlay == kOverlayItemActions || m_overlay == kOverlayAddAllActions;
        bool canUninstall = m_overlay == kOverlayItemActions && SelectedItem() && SelectedItem()->installed;
        int driveRows = installing ? DriveRows() : 0;
        int options = 2 + driveRows + (canUninstall ? 1 : 0);
        if (pressed & kButtonUp)
            m_optionIndex = (m_optionIndex + options - 1) % options;
        if (pressed & kButtonDown)
            m_optionIndex = (m_optionIndex + 1) % options;
        if (pressed & kButtonB)
        {
            m_overlay = kOverlayNone;
            return;
        }
        // The drive row: left/right, or A, picks the next drive.
        if (driveRows && m_optionIndex == 0)
        {
            int count = (int)m_drives.size();
            if (pressed & kButtonLeft)
                m_driveIndex = (m_driveIndex + count - 1) % count;
            if (pressed & (kButtonRight | kButtonA))
                m_driveIndex = (m_driveIndex + 1) % count;
            return;
        }
        if (!(pressed & kButtonA))
            return;
        if (m_optionIndex == options - 1)   // Cancel
            m_overlay = kOverlayNone;
        else if (canUninstall && m_optionIndex == driveRows + 1)
            StartWork(kWorkUninstall, "Removing " + SelectedItem()->name + "...");
        else if (m_overlay == kOverlayItemActions && SelectedItem())
            StartWork(kWorkInstall, "Unlocking " + SelectedItem()->name + " on " + m_drives[m_driveIndex].name);
        else if (m_overlay == kOverlayAddAllActions)
            StartInstallAll();
        else
            StartWork(kWorkActivate, "Activating " + m_profiles[m_profileIndex].info.gamertag);
    }

    Screen& m_screen;
    ScreenId m_screenId;
    Overlay m_overlay;
    PendingWork m_work;
    std::string m_workBaseText;
    std::string m_workText;
    std::string m_workHint;                     // a second line under m_workText, if any
    bool m_workShown;
    ScanFolderJob m_scanFolder;                 // opening a folder, in slices
    ScanProfilesJob m_scanProfiles;             // scanning profiles, in slices
    bool m_openItemsFolderPhase;                // true once OpenItems finished scanning profiles
    std::vector<ProfileEntry> m_openItemsProfiles;
    IndexFoldersJob m_indexFolders;             // building the search index, in slices
    InstallAllJob m_installAll;                 // "Unlock all", while it runs
    bool m_stopInstallAll;                      // B pressed while it runs
    RelicenseInstalledJob m_relicense;          // re-licensing installed items, in slices
    bool m_stopRelicense;                       // B pressed while it runs
    int m_menuIndex;
    std::vector<u32> m_menuArt[kMenuCards];     // the cards' pictures, ARGB at card size

    // Item screen
    std::string m_folder;                       // below AvatarItems, "" at the top
    std::vector<ItemPosition> m_positions;      // where B goes back to
    ItemListing m_listing;
    std::vector<std::vector<u32> > m_tileImages; // the items' previews at tile size
    int m_selected;                             // list rows first, then tiles
    int m_scroll;                               // pixels
    BodyFilter m_bodyFilter;
    StatusFilter m_statusFilter;
    std::vector<int> m_visibleItems;            // indices into m_listing.items passing the filter
    PendingNav m_pendingNav;                    // applied when m_scanFolder finishes
    std::string m_pendingFolder;
    std::string m_pendingSelectPath;            // item path to select once scan finishes
    int m_pendingSelected;
    int m_pendingScroll;
    bool m_pendingFromResults;

    // Search
    std::vector<std::string> m_folderIndex;
    bool m_folderIndexBuilt;
    std::string m_query;
    std::vector<std::string> m_matches;
    std::vector<SearchItemMatch> m_searchOriginItems;
    std::vector<SearchItemMatch> m_itemMatches;
    int m_keyRow;
    int m_keyColumn;
    int m_resultIndex;
    int m_resultScroll;
    ItemPosition m_searchOrigin;
    std::vector<ItemPosition> m_searchOriginPositions;

    std::vector<Drive> m_drives;                // where items can be installed (and are looked for)
    int m_driveIndex;                           // the one picked in the dialogs

    // Profiles
    std::vector<u64> m_licensees;               // XUIDs items get unlocked for
    std::vector<ProfileEntry> m_profiles;
    int m_profileIndex;
    int m_profileScroll;
    ProfileEntry m_signedInOffline;             // offered for activation when "Unlock Items" opened
    bool m_signedInFromProfiles;                // true when triggered from Activate Offline Profile
    std::vector<u64> m_declinedActivations;     // offline XUIDs answered with "Not now"
    bool m_repairSignedOut;                     // the repair question is about m_signedInOffline

    int m_optionIndex;
    std::string m_messageTitle;
    std::vector<std::string> m_messageLines;
    std::string m_toastTitle;
    std::string m_toastText;
    std::vector<u32> m_toastIcon;
    std::vector<u32> m_screenshot;              // the screen to save, taken when asked
    u32 m_toastUntil;
    bool m_quit;
    bool m_dirty;
};

int main()
{
    Screen screen;
    int status = 0;
    if (!screen.Open(&status))
    {
        // Returning ends the title: xsdk closes the GPU and goes back to the dashboard.
        xsdk_log_write("AvatarThriftStore: graphics init failed: 0x%08X", (unsigned)status);
        return 1;
    }

    App app(screen);
    Pad pad;
    while (!app.Quit())
    {
        app.HandleInput(pad.Poll());
        if (pad.ScreenshotPressed())
            app.TakeScreenshot();
        app.RunPendingWork();
        app.LoadVisibleDetails();
        app.Tick();
        // Redraw (and copy to the front buffers) only when something changed.
        if (app.TakeDirty())
        {
            app.Draw();
            screen.Invalidate();
        }
        // Waits for a free front buffer, which paces the loop to the display.
        screen.Present();
    }
    return 0;
}
