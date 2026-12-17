#include "window.h"

#include <commdlg.h>
#include <shlobj.h>
#include <windows.h>

#include <chrono>
#include <thread>
#include <vector>

#include "session.hpp"
#include "tcp.hpp"

#ifdef _MSC_VER
#pragma comment( \
    linker,      \
    "/manifestdependency:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")
#endif

namespace rnd {
namespace {

using namespace std::chrono_literals;
namespace fs = std::filesystem;

// Одна программа — одно окно и один сеанс.
Session session;
bool udp;
std::thread worker;
std::atomic<bool> finished{false};
std::mutex log_mutex;
std::vector<std::wstring> messages;
HFONT heading;

void run_tcp() {
    auto open = [] {
        if (!session.server) {
            return TcpSocket::connect_to(session.address, session.port, &session.stop);
        }
        auto listener = TcpSocket::listen_on(session.address, session.port);
        session.log(L"Сервер ждёт подключения");
        return listener.accept_peer(&session.stop);
    };
    auto peer = open();
    peer.cancel_when(session.stop);
    session.ready = true;
    session.log(L"Соединение установлено");
    std::thread receiver([&] {
        try {
            while (auto file = receive_file(peer, session.folder)) {
                session.log(L"Получено: " + file->path.wstring() + L" (" +
                            std::to_wstring(file->size) + L" байт)");
            }
            if (!session.stop)
                session.log(L"Вторая сторона отключилась");
        } catch (const std::exception& error) {
            if (!session.stop)
                session.log(L"Ошибка приёма: " + describe(error));
        }
        session.stop = true;
    });

    while (!session.stop) {
        if (!session.sending) {
            std::this_thread::sleep_for(30ms);
            continue;
        }
        try {
            const auto path = session.take_file();
            const auto size = send_file(peer, path);
            session.log(L"Отправлено: " + path.filename().wstring() + L" (" +
                        std::to_wstring(size) + L" байт)");
        } catch (const std::exception& error) {
            session.log(L"Ошибка отправки: " + describe(error));
        }
        session.sending = false;
    }
    peer.stop();
    receiver.join();
}

std::wstring field(HWND window, int id) {
    wchar_t buffer[4096]{};
    GetDlgItemTextW(window, id, buffer, 4096);
    return buffer;
}

void refresh(HWND window) {
    const bool active = worker.joinable();
    for (int id : {ID_ADDRESS, ID_PORT, ID_FOLDER, ID_BROWSE}) {
        EnableWindow(GetDlgItem(window, id), !active);
    }
    const bool ready = active && session.ready && !session.stop;
    EnableWindow(GetDlgItem(window, ID_SEND), ready && !session.sending);
    SetDlgItemTextW(window, ID_STATUS,
                    !active           ? L"Не подключено"
                    : !ready          ? L"Ожидание"
                    : session.sending ? L"Отправка…"
                                      : L"На связи");
    SetDlgItemTextW(window, ID_START,
                    active           ? L"Остановить"
                    : session.server ? L"Запустить сервер"
                                     : L"Подключиться");
}

void start(HWND window) {
    session.address     = field(window, ID_ADDRESS);
    session.folder      = field(window, ID_FOLDER);
    BOOL valid          = FALSE;
    const unsigned port = GetDlgItemInt(window, ID_PORT, &valid, FALSE);
    if (!valid || !port || port > 65535 || session.address.empty() || session.folder.empty()) {
        session.log(L"Укажите IPv4, порт от 1 до 65535 и папку приёма");
        return;
    }
    session.port    = static_cast<std::uint16_t>(port);
    session.stop    = false;
    session.ready   = false;
    session.sending = false;
    finished        = false;
    worker          = std::thread([] {
        try {
            fs::create_directories(session.folder);
            if (udp)
                run_udp(session);
            else
                run_tcp();
        } catch (const std::exception& error) {
            if (!session.stop)
                session.log(L"Ошибка: " + describe(error));
        }
        finished = true;
    });
}

void choose_file(HWND window) {
    wchar_t path[4096]{};
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner   = window;
    dialog.lpstrFile   = path;
    dialog.nMaxFile    = 4096;
    dialog.lpstrFilter = L"Все файлы\0*.*\0";
    dialog.Flags       = OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&dialog))
        SetDlgItemTextW(window, ID_FILE, path);
}

void choose_directory(HWND window) {
    BROWSEINFOW dialog{};
    dialog.hwndOwner = window;
    dialog.lpszTitle = L"Куда сохранять файлы?";
    dialog.ulFlags   = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    if (auto item = SHBrowseForFolderW(&dialog)) {
        wchar_t path[MAX_PATH]{};
        if (SHGetPathFromIDListW(item, path))
            SetDlgItemTextW(window, ID_FOLDER, path);
        CoTaskMemFree(item);
    }
}

void show_messages(HWND window) {
    std::vector<std::wstring> pending;
    {
        std::lock_guard<std::mutex> lock(log_mutex);
        pending.swap(messages);
    }
    HWND log = GetDlgItem(window, ID_LOG);
    for (auto& line : pending) {
        line += L"\r\n";
        const int end = GetWindowTextLengthW(log);
        SendMessageW(log, EM_SETSEL, end, end);
        SendMessageW(log, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(line.c_str()));
        SendMessageW(log, EM_SCROLLCARET, 0, 0);
    }
}

INT_PTR CALLBACK dialog_proc(HWND window, UINT msg, WPARAM wparam, LPARAM) {
    if (msg == WM_INITDIALOG) {
        std::wstring title = udp ? L"UDP" : L"TCP";
        title += session.server ? L" · Сервер" : L" · Клиент";
        SetWindowTextW(window, (L"R.N.D  |  " + title).c_str());
        SetDlgItemTextW(window, ID_TITLE, title.c_str());
        LOGFONTW font{};
        GetObjectW(reinterpret_cast<HFONT>(SendMessageW(window, WM_GETFONT, 0, 0)), sizeof(font),
                   &font);
        font.lfWeight = FW_SEMIBOLD;
        font.lfHeight = font.lfHeight * 3 / 2;
        heading       = CreateFontIndirectW(&font);
        SendDlgItemMessageW(window, ID_TITLE, WM_SETFONT, reinterpret_cast<WPARAM>(heading), TRUE);
        SetDlgItemTextW(window, ID_ADDRESS, L"127.0.0.1");
        SetDlgItemInt(window, ID_PORT, udp ? 9001 : 9000, FALSE);
        std::wstring folder = udp ? L"received\\udp-" : L"received\\";
        folder += session.server ? L"server" : L"client";
        SetDlgItemTextW(window, ID_FOLDER, folder.c_str());
        SendDlgItemMessageW(window, ID_LOG, EM_SETLIMITTEXT, 1024 * 1024, 0);
        SetTimer(window, 1, 100, nullptr);
        refresh(window);
        return TRUE;
    }
    if (msg == WM_TIMER) {
        if (worker.joinable() && finished) {
            worker.join();
            session.log(L"Сеанс завершён");
        }
        show_messages(window);
        refresh(window);
        return TRUE;
    }
    if (msg == WM_COMMAND) {
        switch (LOWORD(wparam)) {
            case ID_START:
                if (worker.joinable())
                    session.stop = true;
                else
                    start(window);
                refresh(window);
                return TRUE;
            case ID_BROWSE:
                choose_directory(window);
                return TRUE;
            case ID_CHOOSE:
                choose_file(window);
                return TRUE;
            case ID_SEND: {
                const auto path = field(window, ID_FILE);
                if (path.empty())
                    session.log(L"Выберите файл для отправки");
                else if (session.ready && !session.sending)
                    session.submit(path);
                refresh(window);
                return TRUE;
            }
            case IDCANCEL:
                msg = WM_CLOSE;
                break;
        }
    }
    if (msg == WM_CLOSE) {
        session.stop = true;
        if (worker.joinable())
            worker.join();
        EndDialog(window, 0);
        return TRUE;
    }
    return FALSE;
}

}  // namespace

int run_window(bool server, bool use_udp) {
    FreeConsole();
    SetProcessDPIAware();
    const auto com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    session.server = server;
    udp            = use_udp;
    session.log    = [](std::wstring line) {
        std::lock_guard<std::mutex> lock(log_mutex);
        messages.push_back(std::move(line));
    };
    WinsockSession winsock;
    const auto result =
        DialogBoxW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(ID_WINDOW), nullptr, dialog_proc);
    DeleteObject(heading);
    if (SUCCEEDED(com))
        CoUninitialize();
    return result == -1 ? 1 : 0;
}

}  // namespace rnd
