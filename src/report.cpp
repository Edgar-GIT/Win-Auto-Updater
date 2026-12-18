#include "report.hpp"

#include "textio.hpp"
#include "ui.hpp"

#include <shlobj.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <string>
#include <vector>

namespace Report {
namespace {

using ui::Canvas;
using ui::Color;
using ui::RectF;
using ui::Weight;

constexpr int kDesignW = 780;
constexpr int kDesignH = 620;

enum Button { kNone = 0, kSave, kClose };

// The document flattened into rows of known height (design units).
struct Row {
    enum Kind { Header, Entry, Gap } kind = Gap;
    const Section* section = nullptr;
    const Item* item = nullptr;
    float heightDu = 0.0f;
    float topDu = 0.0f;
};

struct State {
    const Document* document = nullptr;
    std::wstring computer;
    std::vector<Row> rows;
    float contentDu = 0.0f;
    float scale = 1.0f;
    int width = kDesignW;
    int height = kDesignH;
    int scroll = 0;
    int hoverButton = kNone;
    int pressedButton = kNone;
    bool tracking = false;
    HBITMAP background = nullptr;
    int bgW = 0;
    int bgH = 0;
    RECT listRect{};
    RECT buttons[3]{};
    std::wstring savedPath;
};

State* stateOf(HWND hwnd) {
    return reinterpret_cast<State*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
}

int px(const State& s, float du) {
    return static_cast<int>(std::lround(du * s.scale));
}

void buildRows(State& s) {
    s.rows.clear();
    float y = 0.0f;
    const auto add = [&](Row::Kind kind, const Section* section, const Item* item, float h) {
        Row row;
        row.kind = kind;
        row.section = section;
        row.item = item;
        row.heightDu = h;
        row.topDu = y;
        s.rows.push_back(row);
        y += h;
    };
    for (const Section& section : s.document->sections) {
        add(Row::Header, &section, nullptr, 40.0f);
        for (const Item& item : section.items) {
            add(Row::Entry, &section, &item, item.detail.empty() ? 28.0f : 44.0f);
        }
        add(Row::Gap, nullptr, nullptr, 12.0f);
    }
    s.contentDu = y;
}

int contentHeight(const State& s) {
    return px(s, s.contentDu + 12.0f);
}

int maxScroll(const State& s) {
    return std::max<int>(0, contentHeight(s) - (s.listRect.bottom - s.listRect.top));
}

void clampScroll(State& s) {
    s.scroll = std::clamp(s.scroll, 0, maxScroll(s));
}

void layout(State& s, int width, int height) {
    s.width = std::max(1, width);
    s.height = std::max(1, height);
    s.scale = std::clamp(std::min(static_cast<float>(s.width) / kDesignW,
                                  static_cast<float>(s.height) / kDesignH),
                         0.4f, 5.0f);
    const int margin = px(s, 22.0f);
    const int buttonH = px(s, 40.0f);
    const int buttonY = s.height - margin - buttonH;
    s.listRect = RECT{margin, px(s, 84.0f), s.width - margin, buttonY - px(s, 14.0f)};
    const int closeW = px(s, 118.0f);
    const int saveW = px(s, 210.0f);
    s.buttons[kClose] = RECT{s.width - margin - closeW, buttonY, s.width - margin, buttonY + buttonH};
    s.buttons[kSave] = RECT{s.buttons[kClose].left - px(s, 10.0f) - saveW, buttonY,
                            s.buttons[kClose].left - px(s, 10.0f), buttonY + buttonH};
    clampScroll(s);
}

int buttonAt(const State& s, POINT pt) {
    for (int id = kSave; id <= kClose; ++id) {
        if (PtInRect(&s.buttons[id], pt)) {
            return id;
        }
    }
    return kNone;
}

Color markColor(Mark mark) {
    switch (mark) {
        case Mark::Ok:
            return ui::color::green();
        case Mark::Warn:
            return ui::color::amber();
        case Mark::Fail:
            return ui::color::red();
        case Mark::Info:
            break;
    }
    return ui::color::muted();
}

void drawMark(Canvas& canvas, Mark mark, const RectF& box) {
    const Color color = markColor(mark);
    switch (mark) {
        case Mark::Ok:
            canvas.icon(ui::Icon::Check, box, color);
            break;
        case Mark::Fail:
            canvas.icon(ui::Icon::Cross, box, color);
            break;
        case Mark::Warn:
            canvas.icon(ui::Icon::Warning, box, color);
            break;
        case Mark::Info: {
            const float d = box.Width * 0.34f;
            Gdiplus::SolidBrush brush(color);
            canvas.g().FillEllipse(&brush, box.X + (box.Width - d) / 2.0f, box.Y + (box.Height - d) / 2.0f,
                                   d, d);
            break;
        }
    }
}

void renderTo(HDC mem, HDC hdc, State& s) {
    const int w = s.width;
    const int h = s.height;
    if (s.background == nullptr || s.bgW != w || s.bgH != h) {
        if (s.background) {
            DeleteObject(s.background);
        }
        s.background = ui::renderBackground(hdc, w, h);
        s.bgW = w;
        s.bgH = h;
    }
    if (s.background) {
        HDC bg = CreateCompatibleDC(hdc);
        HGDIOBJ oldBg = SelectObject(bg, s.background);
        BitBlt(mem, 0, 0, w, h, bg, 0, 0, SRCCOPY);
        SelectObject(bg, oldBg);
        DeleteDC(bg);
    }
    GdiFlush();

    {
        Canvas canvas(mem, s.scale);
        const float margin = canvas.s(22.0f);
        canvas.text(s.document->title, RectF(margin, canvas.s(16.0f), w - margin * 2, canvas.s(30.0f)), 19.0f,
                    Weight::Semibold, ui::color::text(), ui::kLeft | ui::kVCenter | ui::kEllipsis);
        const std::wstring subtitle =
            s.savedPath.empty() ? s.document->subtitle : L"Guardado em " + s.savedPath;
        canvas.text(subtitle, RectF(margin, canvas.s(48.0f), w - margin * 2, canvas.s(22.0f)), 12.0f,
                    Weight::Regular, s.savedPath.empty() ? ui::color::muted() : ui::color::green(),
                    ui::kLeft | ui::kVCenter | ui::kEllipsis);

        const RectF list = ui::toRectF(s.listRect);
        canvas.glass(list, 8.0f);
        const Gdiplus::GraphicsState saved = canvas.g().Save();
        RectF clip = list;
        clip.Inflate(-1.0f, -1.0f);
        canvas.g().SetClip(clip, Gdiplus::CombineModeIntersect);

        const float padX = canvas.s(18.0f);
        const float originY = list.Y + canvas.s(6.0f) - static_cast<float>(s.scroll);
        const float innerW = list.Width - padX * 2.0f - canvas.s(10.0f);
        for (const Row& row : s.rows) {
            const float y = originY + canvas.s(row.topDu);
            const float rowH = canvas.s(row.heightDu);
            if (y + rowH < list.Y || y > list.GetBottom()) {
                continue;
            }
            if (row.kind == Row::Header) {
                const float summaryW = innerW * 0.45f;
                canvas.text(row.section->title, RectF(list.X + padX, y + canvas.s(10.0f), innerW - summaryW,
                                                      canvas.s(24.0f)),
                            14.0f, Weight::Semibold, ui::color::text(), ui::kLeft | ui::kVCenter | ui::kEllipsis);
                canvas.text(row.section->summary,
                            RectF(list.X + padX + innerW - summaryW, y + canvas.s(10.0f), summaryW,
                                  canvas.s(24.0f)),
                            12.0f, Weight::Regular, ui::color::muted(), ui::kRight | ui::kVCenter | ui::kEllipsis);
                Gdiplus::SolidBrush line(Color(22, 255, 255, 255));
                canvas.g().FillRectangle(&line, list.X + padX, y + canvas.s(37.0f), innerW,
                                         std::max(1.0f, canvas.s(1.0f)));
            } else if (row.kind == Row::Entry) {
                const Item& item = *row.item;
                const float iconSize = canvas.s(14.0f);
                drawMark(canvas, item.mark, RectF(list.X + padX, y + canvas.s(7.0f), iconSize, iconSize));
                const float tx = list.X + padX + iconSize + canvas.s(12.0f);
                const float tw = list.X + padX + innerW - tx;
                canvas.text(item.text, RectF(tx, y + canvas.s(4.0f), tw, canvas.s(20.0f)), 12.5f,
                            Weight::Regular,
                            item.mark == Mark::Info ? ui::color::muted() : ui::color::text(),
                            ui::kLeft | ui::kVCenter | ui::kEllipsis);
                if (!item.detail.empty()) {
                    canvas.text(item.detail, RectF(tx, y + canvas.s(23.0f), tw, canvas.s(17.0f)), 11.0f,
                                Weight::Regular,
                                item.mark == Mark::Fail ? ui::withAlpha(ui::color::red(), 210)
                                                        : ui::color::dim(),
                                ui::kLeft | ui::kVCenter | ui::kEllipsis);
                }
            }
        }
        canvas.g().Restore(saved);

        const int limit = maxScroll(s);
        if (limit > 0) {
            const float trackH = list.Height - canvas.s(12.0f);
            const float thumbH = std::max(canvas.s(28.0f), trackH * list.Height / contentHeight(s));
            const float thumbY = list.Y + canvas.s(6.0f) +
                                 (trackH - thumbH) * static_cast<float>(s.scroll) / static_cast<float>(limit);
            canvas.fillRound(RectF(list.GetRight() - canvas.s(10.0f), thumbY, canvas.s(4.0f), thumbH), 2.0f,
                             Color(90, 255, 255, 255));
        }

        const auto button = [&](int id, const wchar_t* label, ui::ButtonStyle style, ui::Icon icon) {
            ui::ButtonState state;
            state.hover = s.hoverButton == id;
            state.pressed = s.pressedButton == id && s.hoverButton == id;
            canvas.button(ui::toRectF(s.buttons[id]), label, L"", style, state, icon);
        };
        button(kSave, L"Guardar em ficheiro", ui::ButtonStyle::Primary, ui::Icon::Download);
        button(kClose, L"Fechar", ui::ButtonStyle::Glass, ui::Icon::None);
    }
}

void paint(HWND hwnd, State& s) {
    PAINTSTRUCT ps{};
    HDC hdc = BeginPaint(hwnd, &ps);
    const int w = s.width;
    const int h = s.height;
    HDC mem = CreateCompatibleDC(hdc);
    HBITMAP bitmap = CreateCompatibleBitmap(hdc, w, h);
    HGDIOBJ old = SelectObject(mem, bitmap);
    renderTo(mem, hdc, s);
    BitBlt(hdc, 0, 0, w, h, mem, 0, 0, SRCCOPY);
    SelectObject(mem, old);
    DeleteObject(bitmap);
    DeleteDC(mem);
    EndPaint(hwnd, &ps);
}

void finish(HWND hwnd) {
    if (HWND owner = GetWindow(hwnd, GW_OWNER)) {
        EnableWindow(owner, TRUE);
    }
    DestroyWindow(hwnd);
}

void runButton(HWND hwnd, State& s, int id) {
    if (id == kClose) {
        finish(hwnd);
        return;
    }
    if (id == kSave) {
        const std::wstring path = saveToDesktop(*s.document, s.computer);
        if (path.empty()) {
            MessageBoxW(hwnd, L"Não foi possível gravar o relatório no Ambiente de Trabalho.", L"Relatório",
                        MB_OK | MB_ICONWARNING);
        } else {
            s.savedPath = path;
        }
        InvalidateRect(hwnd, nullptr, FALSE);
    }
}

LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    State* s = stateOf(hwnd);
    if (s == nullptr) {
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    switch (msg) {
        case WM_SIZE:
            layout(*s, LOWORD(lParam), HIWORD(lParam));
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_GETMINMAXINFO: {
            auto* info = reinterpret_cast<MINMAXINFO*>(lParam);
            info->ptMinTrackSize.x = 480;
            info->ptMinTrackSize.y = 360;
            return 0;
        }
        case WM_DPICHANGED: {
            const auto* suggested = reinterpret_cast<const RECT*>(lParam);
            if (suggested) {
                SetWindowPos(hwnd, nullptr, suggested->left, suggested->top, suggested->right - suggested->left,
                             suggested->bottom - suggested->top, SWP_NOZORDER | SWP_NOACTIVATE);
            }
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            paint(hwnd, *s);
            return 0;
        case WM_MOUSEMOVE: {
            const POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            if (!s->tracking) {
                TRACKMOUSEEVENT track{};
                track.cbSize = sizeof(track);
                track.dwFlags = TME_LEAVE;
                track.hwndTrack = hwnd;
                TrackMouseEvent(&track);
                s->tracking = true;
            }
            const int button = buttonAt(*s, pt);
            if (button != s->hoverButton) {
                s->hoverButton = button;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_MOUSELEAVE:
            s->tracking = false;
            s->hoverButton = kNone;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_LBUTTONDOWN: {
            const POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            const int button = buttonAt(*s, pt);
            if (button != kNone) {
                s->pressedButton = button;
                SetCapture(hwnd);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            const POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            const int pressed = s->pressedButton;
            s->pressedButton = kNone;
            if (GetCapture() == hwnd) {
                ReleaseCapture();
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            if (pressed != kNone && buttonAt(*s, pt) == pressed) {
                runButton(hwnd, *s, pressed);
            }
            return 0;
        }
        case WM_MOUSEWHEEL:
            s->scroll -= GET_WHEEL_DELTA_WPARAM(wParam) / 120 * px(*s, 84.0f);
            clampScroll(*s);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_SETCURSOR:
            if (LOWORD(lParam) == HTCLIENT && s->hoverButton != kNone) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
            break;
        case WM_KEYDOWN: {
            const int page = std::max<int>(1, s->listRect.bottom - s->listRect.top - px(*s, 40.0f));
            switch (wParam) {
                case VK_ESCAPE:
                    finish(hwnd);
                    return 0;
                case VK_UP:
                    s->scroll -= px(*s, 40.0f);
                    break;
                case VK_DOWN:
                    s->scroll += px(*s, 40.0f);
                    break;
                case VK_PRIOR:
                    s->scroll -= page;
                    break;
                case VK_NEXT:
                case VK_SPACE:
                    s->scroll += page;
                    break;
                case VK_HOME:
                    s->scroll = 0;
                    break;
                case VK_END:
                    s->scroll = maxScroll(*s);
                    break;
                default:
                    return 0;
            }
            clampScroll(*s);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_CLOSE:
            finish(hwnd);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

const wchar_t* markText(Mark mark) {
    switch (mark) {
        case Mark::Ok:
            return L"[OK]    ";
        case Mark::Warn:
            return L"[AVISO] ";
        case Mark::Fail:
            return L"[FALHA] ";
        case Mark::Info:
            break;
    }
    return L"        ";
}

}  // namespace

std::wstring toText(const Document& document) {
    std::wstring out = document.title + L"\r\n" + document.subtitle + L"\r\n";
    for (const Section& section : document.sections) {
        out += L"\r\n" + section.title;
        if (!section.summary.empty()) {
            out += L"  —  " + section.summary;
        }
        out += L"\r\n" + std::wstring(std::max<size_t>(section.title.size(), 8), L'-') + L"\r\n";
        for (const Item& item : section.items) {
            out += markText(item.mark) + item.text + L"\r\n";
            if (!item.detail.empty()) {
                out += L"        " + item.detail + L"\r\n";
            }
        }
    }
    return out;
}

std::wstring saveToDesktop(const Document& document, const std::wstring& computer) {
    PWSTR desktop = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desktop)) || desktop == nullptr) {
        return {};
    }
    const std::filesystem::path folder(desktop);
    CoTaskMemFree(desktop);
    SYSTEMTIME now{};
    GetLocalTime(&now);
    wchar_t stamp[64]{};
    swprintf(stamp, 64, L"%04u-%02u-%02u_%02u%02u", now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute);
    std::wstring name = L"Relatorio_" + (computer.empty() ? std::wstring(L"PC") : computer) + L"_" + stamp +
                        L".txt";
    for (wchar_t& c : name) {
        if (wcschr(L"\\/:*?\"<>|", c) != nullptr) {
            c = L'_';
        }
    }
    const std::filesystem::path file = folder / name;
    return textio::writeFile(file, toText(document), true) ? file.wstring() : std::wstring();
}

#ifdef SU_UI_SNAPSHOT
bool renderPng(const Document& document, const std::wstring& file, int width, int height, int scroll) {
    State state;
    state.document = &document;
    buildRows(state);
    layout(state, width, height);
    state.scroll = scroll;
    clampScroll(state);
    HDC screen = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(screen);
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(screen, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ old = SelectObject(mem, dib);
    renderTo(mem, screen, state);
    GdiFlush();
    CLSID png{};
    CLSIDFromString(L"{557CF406-1A04-11D3-9A73-0000F81EF32E}", &png);
    bool ok = false;
    {
        Gdiplus::Bitmap image(width, height, width * 4, PixelFormat32bppRGB, static_cast<BYTE*>(bits));
        ok = image.Save(file.c_str(), &png, nullptr) == Gdiplus::Ok;
    }
    SelectObject(mem, old);
    DeleteObject(dib);
    DeleteDC(mem);
    ReleaseDC(nullptr, screen);
    if (state.background) {
        DeleteObject(state.background);
    }
    return ok;
}
#endif

void show(HWND parent, HINSTANCE instance, const Document& document, const std::wstring& computer) {
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = wndProc;
        wc.hInstance = instance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"WinAutoUpdaterReport";
        RegisterClassExW(&wc);
        registered = true;
    }

    State state;
    state.document = &document;
    state.computer = computer;
    buildRows(state);

    const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME | WS_MAXIMIZEBOX;
    const DWORD exStyle = WS_EX_DLGMODALFRAME;
    const UINT dpi = ui::dpiForWindow(parent);
    const RECT work = ui::workAreaFor(parent);
    RECT frame{0, 0, 0, 0};
    ui::adjustWindowRect(&frame, style, exStyle, dpi);
    const int frameW = frame.right - frame.left;
    const int frameH = frame.bottom - frame.top;
    float scale = static_cast<float>(dpi) / 96.0f;
    scale = std::min(scale, static_cast<float>(work.right - work.left - frameW - 16) / kDesignW);
    scale = std::min(scale, static_cast<float>(work.bottom - work.top - frameH - 16) / kDesignH);
    scale = std::max(scale, 0.5f);
    const int winW = static_cast<int>(std::lround(kDesignW * scale)) + frameW;
    const int winH = static_cast<int>(std::lround(kDesignH * scale)) + frameH;
    const int x = work.left + std::max<int>(0, (work.right - work.left - winW) / 2);
    const int y = work.top + std::max<int>(0, (work.bottom - work.top - winH) / 2);

    HWND dlg = CreateWindowExW(exStyle, L"WinAutoUpdaterReport", L"Relatório", style, x, y, winW, winH, parent,
                               nullptr, instance, &state);
    if (!dlg) {
        return;
    }
    ui::applyDarkFrame(dlg);
    EnableWindow(parent, FALSE);
    ShowWindow(dlg, SW_SHOW);
    SetFocus(dlg);

    MSG msg{};
    while (IsWindow(dlg) && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    EnableWindow(parent, TRUE);
    SetForegroundWindow(parent);
    if (state.background) {
        DeleteObject(state.background);
    }
}

}  // namespace Report
