#include "ShellContextMenu.h"

#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <filesystem>

namespace ffui {
namespace {

constexpr UINT kShellCmdFirst = 1;
constexpr UINT kShellCmdLast = 0x7FFF;

IContextMenu2* gActiveMenu2 = nullptr;
IContextMenu3* gActiveMenu3 = nullptr;
WNDPROC gPrevOwnerProc = nullptr;

LRESULT CALLBACK ShellMenuSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (gActiveMenu3 != nullptr) {
        LRESULT lr = 0;
        if (SUCCEEDED(gActiveMenu3->HandleMenuMsg2(msg, wParam, lParam, &lr))) {
            return lr;
        }
    } else if (gActiveMenu2 != nullptr) {
        if (msg == WM_INITMENUPOPUP || msg == WM_DRAWITEM || msg == WM_MEASUREITEM) {
            if (SUCCEEDED(gActiveMenu2->HandleMenuMsg(msg, wParam, lParam))) {
                return (msg == WM_INITMENUPOPUP) ? 0 : TRUE;
            }
        }
    }
    return CallWindowProcW(gPrevOwnerProc, hwnd, msg, wParam, lParam);
}

} // namespace

bool ShowNativeShellContextMenu(HWND owner, const std::vector<std::wstring>& paths, POINT pt) {
    if (!owner || paths.empty()) return false;

    std::vector<PIDLIST_ABSOLUTE> fullPidls;
    fullPidls.reserve(paths.size());
    for (const auto& p : paths) {
        PIDLIST_ABSOLUTE pidl = nullptr;
        if (SUCCEEDED(SHParseDisplayName(p.c_str(), nullptr, &pidl, 0, nullptr)) && pidl != nullptr) {
            fullPidls.push_back(pidl);
        }
    }
    if (fullPidls.empty()) return false;

    auto freeAll = [&]() {
        for (PIDLIST_ABSOLUTE pidl : fullPidls) {
            CoTaskMemFree(pidl);
        }
    };

    Microsoft::WRL::ComPtr<IShellFolder> parentFolder;
    std::vector<PCUITEMID_CHILD> childPidls;
    childPidls.reserve(fullPidls.size());
    for (size_t i = 0; i < fullPidls.size(); ++i) {
        PCUITEMID_CHILD child = nullptr;
        Microsoft::WRL::ComPtr<IShellFolder> folder;
        if (FAILED(SHBindToParent(fullPidls[i], IID_PPV_ARGS(&folder), &child)) || !folder || !child) {
            continue;
        }
        if (i == 0) {
            parentFolder = folder;
            childPidls.push_back(child);
        } else {
            // Verify same parent directory before grouping into a multi-item shell menu.
            const std::filesystem::path p0 = std::filesystem::path(paths[0]).parent_path();
            const std::filesystem::path pi = std::filesystem::path(paths[i]).parent_path();
            if (_wcsicmp(p0.c_str(), pi.c_str()) == 0) {
                childPidls.push_back(child);
            }
        }
    }
    if (!parentFolder || childPidls.empty()) {
        freeAll();
        return false;
    }

    Microsoft::WRL::ComPtr<IContextMenu> ctxMenu;
    if (FAILED(parentFolder->GetUIObjectOf(owner, static_cast<UINT>(childPidls.size()),
                                           childPidls.data(), IID_IContextMenu, nullptr,
                                           reinterpret_cast<void**>(ctxMenu.GetAddressOf()))) || !ctxMenu) {
        freeAll();
        return false;
    }

    HMENU hMenu = CreatePopupMenu();
    if (!hMenu) {
        freeAll();
        return false;
    }

    const UINT flags = CMF_NORMAL | ((GetKeyState(VK_SHIFT) & 0x8000) ? CMF_EXTENDEDVERBS : 0u);
    if (FAILED(ctxMenu->QueryContextMenu(hMenu, 0, kShellCmdFirst, kShellCmdLast, flags))) {
        DestroyMenu(hMenu);
        freeAll();
        return false;
    }

    Microsoft::WRL::ComPtr<IContextMenu2> ctxMenu2;
    Microsoft::WRL::ComPtr<IContextMenu3> ctxMenu3;
    ctxMenu.As(&ctxMenu2);
    ctxMenu.As(&ctxMenu3);

    gActiveMenu2 = ctxMenu2.Get();
    gActiveMenu3 = ctxMenu3.Get();
    gPrevOwnerProc = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(owner, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&ShellMenuSubclassProc)));

    const UINT cmd = static_cast<UINT>(TrackPopupMenuEx(
        hMenu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, pt.x, pt.y, owner, nullptr));

    SetWindowLongPtrW(owner, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(gPrevOwnerProc));
    gPrevOwnerProc = nullptr;
    gActiveMenu2 = nullptr;
    gActiveMenu3 = nullptr;

    if (cmd >= kShellCmdFirst && cmd <= kShellCmdLast) {
        CMINVOKECOMMANDINFOEX ici{};
        ici.cbSize = sizeof(ici);
        ici.fMask = CMIC_MASK_UNICODE | CMIC_MASK_PTINVOKE;
        ici.hwnd = owner;
        ici.lpVerb = MAKEINTRESOURCEA(cmd - kShellCmdFirst);
        ici.lpVerbW = MAKEINTRESOURCEW(cmd - kShellCmdFirst);
        ici.nShow = SW_SHOWNORMAL;
        ici.ptInvoke = pt;
        ctxMenu->InvokeCommand(reinterpret_cast<CMINVOKECOMMANDINFO*>(&ici));
    }

    DestroyMenu(hMenu);
    freeAll();
    return true;
}

} // namespace ffui
