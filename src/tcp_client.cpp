#include "tcp_console.hpp"
#include "session.hpp"

int wmain(int argc, wchar_t* argv[]) {
    if (argc == 1)
        return rnd::run_window(false, false);
    if (argc == 2 && std::wstring(argv[1]) == L"--console")
        argc = 1;
    return rnd::run_console(argc, argv, false);
}
