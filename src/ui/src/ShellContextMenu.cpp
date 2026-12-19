#include "ShellContextMenu.h"

#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <filesystem>

namespace ffui {
namespace {

constexpr UINT kShellCmdFirst = 1;
constexpr UINT kShellCmdLast = 0x7FFF;
constexpr UINT_PTR kShellMenuSubclassId = 0x46534D31; // 'FSM1'

struct ShellMenuSubclassState {
    IContextMenu2* menu2 = nullptr;
    IContextMenu3* menu3 = nullptr;
};

LRESULT CALLBACK ShellMenuSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                       UINT_PTR subclassId, DWORD_PTR refData) {
    auto* state = reinterpret_cast<ShellMenuSubclassState*>(refData);
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, ShellMenuSubclassProc, subclassId);
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }
    if (state != nullptr) {
        if (state->menu3 != nullptr) {
            LRESULT lr = 0;
            if (SUCCEEDED(state->menu3->HandleMenuMsg2(msg, wParam, lParam, &lr))) {
                return lr;
            }
        } else if (state->menu2 != nullptr) {
            if (msg == WM_INITMENUPOPUP || msg == WM_DRAWITEM || msg == WM_MEASUREITEM) {
                if (SUCCEEDED(state->menu2->HandleMenuMsg(msg, wParam, lParam))) {
                    return (msg == WM_INITMENUPOPUP) ? 0 : TRUE;
                }
            }
        }
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

} // namespace

bool ShowNativeShellContextMenu(HWND owner, const std::vector<std::wstring>& paths, POINT pt) {
    if (!owner || paths.empty()) return false;

    struct ParsedMenuPath {
        PIDLIST_ABSOLUTE pidl = nullptr;
        std::wstring path;
    };
    std::vector<ParsedMenuPath> parsed;
    parsed.reserve(paths.size());
    for (const auto& p : paths) {
        PIDLIST_ABSOLUTE pidl = nullptr;
        if (SUCCEEDED(SHParseDisplayName(p.c_str(), nullptr, &pidl, 0, nullptr)) && pidl != nullptr) {
            parsed.push_back({pidl, p});
        }
    }
    if (parsed.empty()) return false;

    auto freeAll = [&]() {
        for (const auto& item : parsed) {
            CoTaskMemFree(item.pidl);
        }
    };

    Microsoft::WRL::ComPtr<IShellFolder> parentFolder;
    std::vector<PCUITEMID_CHILD> childPidls;
    childPidls.reserve(parsed.size());
    std::filesystem::path firstParent;
    for (size_t i = 0; i < parsed.size(); ++i) {
        PCUITEMID_CHILD child = nullptr;
        Microsoft::WRL::ComPtr<IShellFolder> folder;
        if (FAILED(SHBindToParent(parsed[i].pidl, IID_PPV_ARGS(&folder), &child)) || !folder || !child) {
            continue;
        }
        if (!parentFolder) {
            parentFolder = folder;
            firstParent = std::filesystem::path(parsed[i].path).parent_path();
            childPidls.push_back(child);
        } else {
            // Verify same parent directory before grouping into a multi-item shell menu.
            const std::filesystem::path pi = std::filesystem::path(parsed[i].path).parent_path();
            if (_wcsicmp(firstParent.c_str(), pi.c_str()) == 0) {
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

    ShellMenuSubclassState subclassState{ctxMenu2.Get(), ctxMenu3.Get()};
    const BOOL subclassed = SetWindowSubclass(
        owner, ShellMenuSubclassProc, kShellMenuSubclassId, reinterpret_cast<DWORD_PTR>(&subclassState));

    const UINT cmd = static_cast<UINT>(TrackPopupMenuEx(
        hMenu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, pt.x, pt.y, owner, nullptr));

    if (subclassed) {
        RemoveWindowSubclass(owner, ShellMenuSubclassProc, kShellMenuSubclassId);
    }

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
