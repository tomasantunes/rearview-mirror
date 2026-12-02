#include "camera.h"

#include <shellapi.h>
#include <windowsx.h>

#include <memory>

namespace {

// Tamanho em píxeis físicos: 250 px de altura em 16:10.
constexpr int kHeight = 250;
constexpr int kWidth = kHeight * 16 / 10;
constexpr int kMargin = 8;
constexpr int kButtonSize = 28;

constexpr wchar_t kAppName[] = L"Rearview Mirror";
constexpr wchar_t kClassName[] = L"RearviewMirrorWindow";
constexpr wchar_t kMutexName[] = L"Local\\RearviewMirrorSingleInstance";

constexpr UINT WM_APP_TRAY = WM_APP + 1;
constexpr UINT WM_APP_FRAME = WM_APP + 2;
constexpr UINT WM_APP_SHOW = WM_APP + 3;
constexpr UINT kTrayId = 1;

enum Command : UINT { CmdToggle = 1, CmdMirror, CmdExit };
enum class Button { None, Minimize, Close };

struct App {
    HWND hwnd = nullptr;
    HICON icon = nullptr;
    HFONT font = nullptr;
    HDC backDc = nullptr;
    HBITMAP backBitmap = nullptr;
    HGDIOBJ oldBitmap = nullptr;
    UINT taskbarCreated = 0;
    bool visible = false;
    bool mirrored = true;
    bool mouseInside = false;
    Button hot = Button::None;
    Button pressed = Button::None;
    ULONGLONG lastTrayClick = 0;
    std::atomic<bool> framePending{false};
    std::unique_ptr<Camera> camera;
};

App g;

RECT ButtonRect(Button button) {
    const int right = button == Button::Close ? kWidth : kWidth - kButtonSize;
    return {right - kButtonSize, 0, right, kButtonSize};
}

Button HitTest(POINT pt) {
    for (Button button : {Button::Minimize, Button::Close}) {
        const RECT rc = ButtonRect(button);
        if (PtInRect(&rc, pt))
            return button;
    }
    return Button::None;
}

// Ícone desenhado em código: um pequeno espelho retrovisor com lente.
HICON CreateAppIcon() {
    constexpr int size = 32;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = size;
    bi.bmiHeader.biHeight = -size;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP color = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HBITMAP mask = CreateBitmap(size, size, 1, 1, nullptr);
    HICON icon = nullptr;
    if (color && mask) {
        auto* px = static_cast<uint32_t*>(bits);
        for (int y = 0; y < size; ++y) {
            for (int x = 0; x < size; ++x) {
                const int cx = 2 * x - 31, cy = 2 * y - 31;
                const int r2 = cx * cx + cy * cy;
                uint32_t c = 0;
                if (x >= 1 && x <= 30 && y >= 5 && y <= 26)
                    c = 0xFF2D7DD2;
                if (r2 <= 18 * 18)
                    c = 0xFFFFFFFF;
                if (r2 <= 11 * 11)
                    c = 0xFF12304F;
                px[y * size + x] = c;
            }
        }
        ICONINFO info{};
        info.fIcon = TRUE;
        info.hbmMask = mask;
        info.hbmColor = color;
        icon = CreateIconIndirect(&info);
    }
    if (color)
        DeleteObject(color);
    if (mask)
        DeleteObject(mask);
    return icon;
}

NOTIFYICONDATAW TrayData() {
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = g.hwnd;
    nid.uID = kTrayId;
    return nid;
}

void AddTrayIcon() {
    NOTIFYICONDATAW nid = TrayData();
    nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP;
    nid.uCallbackMessage = WM_APP_TRAY;
    nid.hIcon = g.icon;
    wcscpy_s(nid.szTip, kAppName);
    Shell_NotifyIconW(NIM_ADD, &nid);
    nid.uVersion = NOTIFYICON_VERSION_4;
    Shell_NotifyIconW(NIM_SETVERSION, &nid);
}

void RemoveTrayIcon() {
    NOTIFYICONDATAW nid = TrayData();
    Shell_NotifyIconW(NIM_DELETE, &nid);
}

// Canto inferior direito da área de trabalho (que já exclui a barra de tarefas).
void PlaceWindow() {
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    SetWindowPos(g.hwnd, HWND_TOPMOST, work.right - kWidth - kMargin,
                 work.bottom - kHeight - kMargin, kWidth, kHeight, SWP_NOACTIVATE);
}

void ShowMirror(bool show) {
    if (show) {
        PlaceWindow();
        ShowWindow(g.hwnd, SW_SHOWNOACTIVATE);
    } else {
        if (GetCapture() == g.hwnd)
            ReleaseCapture();
        ShowWindow(g.hwnd, SW_HIDE);
    }
    g.visible = show;
    g.mouseInside = false;
    g.hot = g.pressed = Button::None;
    g.camera->SetActive(show); // na bandeja a câmara fica desligada
    InvalidateRect(g.hwnd, nullptr, FALSE);
}

void ShowMenu(POINT pt) {
    HMENU menu = CreatePopupMenu();
    if (!menu)
        return;
    AppendMenuW(menu, MF_STRING, CmdToggle, g.visible ? L"Minimizar para a bandeja" : L"Mostrar");
    AppendMenuW(menu, MF_STRING | (g.mirrored ? MF_CHECKED : 0), CmdMirror, L"Espelhar imagem");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, CmdExit, L"Sair");
    SetMenuDefaultItem(menu, CmdToggle, FALSE);

    // Necessário para o menu fechar ao clicar fora dele.
    SetForegroundWindow(g.hwnd);
    const UINT cmd = static_cast<UINT>(TrackPopupMenuEx(
        menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON | TPM_BOTTOMALIGN,
        pt.x, pt.y, g.hwnd, nullptr));
    PostMessageW(g.hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);

    switch (cmd) {
    case CmdToggle:
        ShowMirror(!g.visible);
        break;
    case CmdMirror:
        g.mirrored = !g.mirrored;
        g.camera->SetMirrored(g.mirrored);
        break;
    case CmdExit:
        DestroyWindow(g.hwnd);
        break;
    }
}

void DrawButton(HDC dc, Button button) {
    const RECT rc = ButtonRect(button);
    COLORREF color = RGB(40, 40, 40);
    if (g.hot == button)
        color = button == Button::Close ? RGB(196, 43, 28) : RGB(90, 90, 90);
    SetDCBrushColor(dc, color);
    FillRect(dc, &rc, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));

    HGDIOBJ oldPen = SelectObject(dc, GetStockObject(DC_PEN));
    SetDCPenColor(dc, RGB(255, 255, 255));
    const int cx = (rc.left + rc.right) / 2;
    const int cy = (rc.top + rc.bottom) / 2;
    if (button == Button::Close) {
        MoveToEx(dc, cx - 5, cy - 5, nullptr);
        LineTo(dc, cx + 6, cy + 6);
        MoveToEx(dc, cx + 5, cy - 5, nullptr);
        LineTo(dc, cx - 6, cy + 6);
    } else {
        MoveToEx(dc, cx - 5, cy, nullptr);
        LineTo(dc, cx + 6, cy);
    }
    SelectObject(dc, oldPen);
}

void Render(HDC dc) {
    g.camera->WithFrame([&](const Frame& frame, const std::wstring& status) {
        if (frame.width > 0) {
            BITMAPINFO bi{};
            bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bi.bmiHeader.biWidth = frame.width;
            bi.bmiHeader.biHeight = -frame.height;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            SetStretchBltMode(dc, HALFTONE);
            SetBrushOrgEx(dc, 0, 0, nullptr);
            StretchDIBits(dc, 0, 0, kWidth, kHeight, 0, 0, frame.width, frame.height,
                          frame.pixels.data(), &bi, DIB_RGB_COLORS, SRCCOPY);
            return;
        }

        RECT all{0, 0, kWidth, kHeight};
        SetDCBrushColor(dc, RGB(24, 24, 24));
        FillRect(dc, &all, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        HGDIOBJ oldFont = SelectObject(dc, g.font);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(220, 220, 220));
        constexpr UINT flags = DT_CENTER | DT_WORDBREAK | DT_NOPREFIX;
        RECT text{0, 0, kWidth - 40, 0};
        const int height = DrawTextW(dc, status.c_str(), -1, &text, flags | DT_CALCRECT);
        text = {20, (kHeight - height) / 2, kWidth - 20, (kHeight + height) / 2};
        DrawTextW(dc, status.c_str(), -1, &text, flags);
        SelectObject(dc, oldFont);
    });

    // Os botões só aparecem com o rato sobre a janela.
    if (g.mouseInside) {
        DrawButton(dc, Button::Minimize);
        DrawButton(dc, Button::Close);
    }
}

void OnPaint() {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(g.hwnd, &ps);
    if (!g.backDc) {
        g.backDc = CreateCompatibleDC(dc);
        g.backBitmap = CreateCompatibleBitmap(dc, kWidth, kHeight);
        g.oldBitmap = SelectObject(g.backDc, g.backBitmap);
    }
    Render(g.backDc);
    BitBlt(dc, 0, 0, kWidth, kHeight, g.backDc, 0, 0, SRCCOPY);
    EndPaint(g.hwnd, &ps);
}

void OnMouseMove(POINT pt) {
    if (!g.mouseInside) {
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, g.hwnd, 0};
        TrackMouseEvent(&tme);
        g.mouseInside = true;
        InvalidateRect(g.hwnd, nullptr, FALSE);
    }
    const Button hot = HitTest(pt);
    if (hot != g.hot) {
        g.hot = hot;
        InvalidateRect(g.hwnd, nullptr, FALSE);
    }
}

void OnButtonUp(POINT pt) {
    const Button pressed = g.pressed;
    g.pressed = Button::None;
    if (GetCapture() == g.hwnd)
        ReleaseCapture();
    if (pressed == Button::None || HitTest(pt) != pressed)
        return;
    if (pressed == Button::Minimize)
        ShowMirror(false);
    else
        DestroyWindow(g.hwnd);
}

void OnTray(WPARAM wParam, LPARAM lParam) {
    switch (LOWORD(lParam)) {
    case NIN_SELECT:
    case NIN_KEYSELECT: {
        // Um duplo clique gera dois eventos; contar apenas o primeiro.
        const ULONGLONG now = GetTickCount64();
        if (now - g.lastTrayClick < GetDoubleClickTime())
            break;
        g.lastTrayClick = now;
        ShowMirror(!g.visible);
        break;
    }
    case WM_CONTEXTMENU:
        ShowMenu({GET_X_LPARAM(wParam), GET_Y_LPARAM(wParam)});
        break;
    }
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == g.taskbarCreated && msg != 0) {
        AddTrayIcon(); // o Explorador foi reiniciado
        return 0;
    }

    switch (msg) {
    case WM_PAINT:
        OnPaint();
        return 0;
    case WM_ERASEBKGND:
        return 1;

    case WM_APP_FRAME:
        g.framePending = false;
        if (g.visible)
            InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_APP_TRAY:
        OnTray(wParam, lParam);
        return 0;
    case WM_APP_SHOW:
        ShowMirror(true);
        return 0;

    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_MOUSEMOVE:
        OnMouseMove({GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
        return 0;
    case WM_MOUSELEAVE:
        g.mouseInside = false;
        g.hot = Button::None;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_LBUTTONDOWN:
        g.pressed = HitTest({GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
        if (g.pressed != Button::None)
            SetCapture(hwnd);
        return 0;
    case WM_LBUTTONUP:
        OnButtonUp({GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
        return 0;
    case WM_CAPTURECHANGED:
        g.pressed = Button::None;
        return 0;
    case WM_RBUTTONUP: {
        POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        ClientToScreen(hwnd, &pt);
        ShowMenu(pt);
        return 0;
    }

    case WM_SYSCOMMAND:
        if ((wParam & 0xFFF0) == SC_MINIMIZE) {
            ShowMirror(false);
            return 0;
        }
        break;

    case WM_SETTINGCHANGE:
        if (wParam == SPI_SETWORKAREA && g.visible)
            PlaceWindow();
        break;
    case WM_DISPLAYCHANGE:
    case WM_DPICHANGED:
        // Mantém sempre 400x250 px físicos, independentemente do DPI.
        if (g.visible)
            PlaceWindow();
        return 0;

    case WM_DESTROY:
        RemoveTrayIcon();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

int WINAPI wWinMain(_In_ HINSTANCE instance, _In_opt_ HINSTANCE, _In_ PWSTR, _In_ int) {
    HANDLE mutex = CreateMutexW(nullptr, FALSE, kMutexName);
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        // Já está a correr: mostrar a janela existente.
        if (HWND existing = FindWindowW(kClassName, nullptr))
            PostMessageW(existing, WM_APP_SHOW, 0, 0);
        CloseHandle(mutex);
        return 0;
    }

    g.icon = CreateAppIcon();
    g.font = CreateFontW(-16, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                         OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                         DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    g.taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = instance;
    wc.hIcon = g.icon;
    wc.hIconSm = g.icon;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kClassName;
    if (!RegisterClassExW(&wc))
        return 1;

    // WS_EX_TOOLWINDOW: sem botão na barra de tarefas; NOACTIVATE: não rouba o foco.
    g.hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kClassName,
                             kAppName, WS_POPUP, 0, 0, kWidth, kHeight, nullptr, nullptr,
                             instance, nullptr);
    if (!g.hwnd)
        return 1;

    g.camera = std::make_unique<Camera>(16, 10, [] {
        // No máximo uma mensagem pendente, para não encher a fila.
        if (!g.framePending.exchange(true) && !PostMessageW(g.hwnd, WM_APP_FRAME, 0, 0))
            g.framePending = false;
    });
    if (!g.camera->Start())
        return 1;

    AddTrayIcon();
    ShowMirror(true);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    // Se o driver estiver bloqueado, não deixar o processo pendurado.
    if (!g.camera->Shutdown(3000))
        TerminateProcess(GetCurrentProcess(), 0);
    g.camera.reset();

    if (g.backDc) {
        SelectObject(g.backDc, g.oldBitmap);
        DeleteObject(g.backBitmap);
        DeleteDC(g.backDc);
    }
    DeleteObject(g.font);
    DestroyIcon(g.icon);
    if (mutex)
        CloseHandle(mutex);
    return 0;
}
