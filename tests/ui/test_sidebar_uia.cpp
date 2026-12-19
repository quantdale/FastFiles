#include "NavigationSidebar.h"
#include "UiaRuntimeIds.h"
#include "../TestSupport.h"

#include <combaseapi.h>
#include <iostream>
#include <string>
#include <vector>
#include <wrl/client.h>

namespace {

using fftest::Check;

std::wstring GetBstrProperty(IRawElementProviderSimple* provider, PROPERTYID propId, HRESULT* outHr = nullptr) {
    VARIANT v{};
    VariantInit(&v);
    const HRESULT hr = provider->GetPropertyValue(propId, &v);
    if (outHr != nullptr) *outHr = hr;
    std::wstring result;
    if (SUCCEEDED(hr) && v.vt == VT_BSTR && v.bstrVal != nullptr) {
        result.assign(v.bstrVal, SysStringLen(v.bstrVal));
    }
    VariantClear(&v);
    return result;
}

int GetIntProperty(IRawElementProviderSimple* provider, PROPERTYID propId, HRESULT* outHr = nullptr) {
    VARIANT v{};
    VariantInit(&v);
    const HRESULT hr = provider->GetPropertyValue(propId, &v);
    if (outHr != nullptr) *outHr = hr;
    int result = 0;
    if (SUCCEEDED(hr) && v.vt == VT_I4) {
        result = v.lVal;
    }
    VariantClear(&v);
    return result;
}

std::vector<int> GetRuntimeIdVector(IRawElementProviderFragment* fragment, HRESULT* outHr = nullptr) {
    SAFEARRAY* arr = nullptr;
    const HRESULT hr = fragment->GetRuntimeId(&arr);
    if (outHr != nullptr) *outHr = hr;
    std::vector<int> ids;
    if (SUCCEEDED(hr) && arr != nullptr) {
        LONG lower = 0;
        LONG upper = -1;
        if (SUCCEEDED(SafeArrayGetLBound(arr, 1, &lower)) &&
            SUCCEEDED(SafeArrayGetUBound(arr, 1, &upper)) && upper >= lower) {
            for (LONG i = lower; i <= upper; ++i) {
                int val = 0;
                if (SUCCEEDED(SafeArrayGetElement(arr, &i, &val))) {
                    ids.push_back(val);
                }
            }
        }
        SafeArrayDestroy(arr);
    }
    return ids;
}

std::vector<int> ExpectedChildRuntimeId(const std::vector<int>& suffix) {
    std::vector<int> expected;
    expected.reserve(suffix.size() + 1);
    expected.push_back(UiaAppendRuntimeId);
    expected.insert(expected.end(), suffix.begin(), suffix.end());
    return expected;
}

std::vector<Microsoft::WRL::ComPtr<IRawElementProviderFragment>> EnumerateChildren(IRawElementProviderFragment* parent) {
    std::vector<Microsoft::WRL::ComPtr<IRawElementProviderFragment>> out;
    Microsoft::WRL::ComPtr<IRawElementProviderFragment> current;
    if (FAILED(parent->Navigate(NavigateDirection_FirstChild, &current)) || !current) return out;
    while (current) {
        out.push_back(current);
        Microsoft::WRL::ComPtr<IRawElementProviderFragment> next;
        if (FAILED(current->Navigate(NavigateDirection_NextSibling, &next))) break;
        current = next;
    }
    return out;
}

HWND CreateHostWindow() {
    static constexpr wchar_t kHostClass[] = L"FastFilesSidebarUiaTestHost";
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kHostClass;
    RegisterClassW(&wc);
    return CreateWindowExW(0, kHostClass, L"SidebarHost", WS_OVERLAPPEDWINDOW,
                           40, 40, 400, 720, nullptr, nullptr, wc.hInstance, nullptr);
}

} // namespace

int main() {
    fftest::ScopedTestAppDataSandbox appDataSandbox;
    Check(appDataSandbox.IsActive(), "sidebar uia test isolates LOCALAPPDATA/APPDATA in temp sandbox");
    (void)CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    HWND host = CreateHostWindow();
    Check(host != nullptr, "host window created");
    if (host == nullptr) return 1;

    ffui::NavigationWorkspace workspace(L"");
    workspace.State().sidebarCollapsed = false;
    workspace.State().bookmarks.clear();
    workspace.AddBookmark(L"C:\\TestBookmarkAlpha", L"BookmarkAlpha");
    workspace.AddBookmark(L"C:\\TestBookmarkBeta", L"BookmarkBeta");
    workspace.State().bookmarks.push_back({L"", L"UnavailableBookmark"});

    std::vector<ffui::NavigationSidebar::NavigationTarget> activations;
    auto sidebar = std::make_unique<ffui::NavigationSidebar>();
    const bool ok = sidebar->Initialize(host, &workspace, [&activations](const ffui::NavigationSidebar::NavigationTarget& target) {
        activations.push_back(target);
    });
    Check(ok, "NavigationSidebar initialized");
    sidebar->UpdateLayout();

    IRawElementProviderFragmentRoot* rawRoot = sidebar->EnsureUiaProvider();
    Check(rawRoot != nullptr, "EnsureUiaProvider returned fragment root");
    Microsoft::WRL::ComPtr<IRawElementProviderFragmentRoot> root(rawRoot);
    Microsoft::WRL::ComPtr<IRawElementProviderFragment> rootFrag;
    Microsoft::WRL::ComPtr<IRawElementProviderSimple> rootSimple;
    Microsoft::WRL::ComPtr<ISelectionProvider> rootSelection;
    Check(SUCCEEDED(root.As(&rootFrag)), "root implements IRawElementProviderFragment");
    Check(SUCCEEDED(root.As(&rootSimple)), "root implements IRawElementProviderSimple");
    Check(SUCCEEDED(root.As(&rootSelection)), "root implements ISelectionProvider");

    Check(GetIntProperty(rootSimple.Get(), UIA_ControlTypePropertyId) == UIA_ListControlTypeId,
          "root control type is List");
    Check(GetBstrProperty(rootSimple.Get(), UIA_NamePropertyId) == L"Navigation",
          "root Name is Navigation");
    Check(GetBstrProperty(rootSimple.Get(), UIA_AutomationIdPropertyId) == L"NavigationSidebar",
          "root AutomationId is NavigationSidebar");

    UiaRect rootBounds{};
    Check(SUCCEEDED(rootFrag->get_BoundingRectangle(&rootBounds)) && rootBounds.width > 0 && rootBounds.height > 0,
          "root has valid non-empty bounding rectangle");

    // 1. Expanded mode enumeration
    auto expandedChildren = EnumerateChildren(rootFrag.Get());
    Check(expandedChildren.size() >= 6, "expanded mode exposes toggle + core items + bookmarks");

    // First child must be the Collapse navigation toggle button
    Microsoft::WRL::ComPtr<IRawElementProviderSimple> toggleSimple;
    Microsoft::WRL::ComPtr<IInvokeProvider> toggleInvoke;
    Check(SUCCEEDED(expandedChildren[0].As(&toggleSimple)), "toggle implements Simple");
    Check(SUCCEEDED(expandedChildren[0].As(&toggleInvoke)), "toggle implements Invoke");
    Check(GetIntProperty(toggleSimple.Get(), UIA_ControlTypePropertyId) == UIA_ButtonControlTypeId,
          "toggle control type is Button");
    Check(GetBstrProperty(toggleSimple.Get(), UIA_NamePropertyId) == L"Collapse navigation",
          "toggle Name is Collapse navigation");
    const auto toggleRid = GetRuntimeIdVector(expandedChildren[0].Get());
    Check(toggleRid == ExpectedChildRuntimeId(ffui::UiaSidebarToggleRuntimeId()),
          "toggle runtime ID prepends UiaAppendRuntimeId and uses kUiaNsSidebar");

    // Verify section headers are skipped and actionable rows have valid properties + rects
    Microsoft::WRL::ComPtr<IRawElementProviderFragment> homeRow;
    Microsoft::WRL::ComPtr<IRawElementProviderFragment> searchRow;
    Microsoft::WRL::ComPtr<IRawElementProviderFragment> storageRow;
    Microsoft::WRL::ComPtr<IRawElementProviderFragment> bookmarkAlphaRow;
    Microsoft::WRL::ComPtr<IRawElementProviderFragment> unavailableRow;
    bool sawSectionHeader = false;
    for (size_t i = 1; i < expandedChildren.size(); ++i) {
        Microsoft::WRL::ComPtr<IRawElementProviderSimple> simple;
        Check(SUCCEEDED(expandedChildren[i].As(&simple)), "row implements Simple");
        const std::wstring name = GetBstrProperty(simple.Get(), UIA_NamePropertyId);
        if (name == L"Drives" || name == L"Known Folders" || name == L"Pinned") {
            sawSectionHeader = true;
        }
        Check(GetIntProperty(simple.Get(), UIA_ControlTypePropertyId) == UIA_ListItemControlTypeId,
              "actionable row control type is ListItem");
        const auto rid = GetRuntimeIdVector(expandedChildren[i].Get());
        Check(rid.size() == 6 && rid[0] == UiaAppendRuntimeId && rid[1] == ffui::kUiaNsSidebar && rid[2] == 3,
              "row runtime ID prepends UiaAppendRuntimeId and is namespace-scoped with stable hash");
        UiaRect rect{};
        Check(SUCCEEDED(expandedChildren[i]->get_BoundingRectangle(&rect)) && rect.width > 0 && rect.height > 0,
              "row has non-empty bounding rect");
        if (name == L"Home") homeRow = expandedChildren[i];
        if (name == L"Fast Search") searchRow = expandedChildren[i];
        if (name == L"Storage Analysis") storageRow = expandedChildren[i];
        if (name == L"BookmarkAlpha") bookmarkAlphaRow = expandedChildren[i];
        if (name == L"UnavailableBookmark") unavailableRow = expandedChildren[i];
    }
    Check(!sawSectionHeader, "non-interactive section headers are not exposed as children");
    Check(homeRow != nullptr && searchRow != nullptr && storageRow != nullptr &&
              bookmarkAlphaRow != nullptr && unavailableRow != nullptr,
          "Home, Fast Search, Storage Analysis, BookmarkAlpha, and UnavailableBookmark rows found");

    // Disabled row must reject Invoke() and Select() with UIA_E_ELEMENTNOTENABLED
    {
        Microsoft::WRL::ComPtr<IInvokeProvider> unavailInvoke;
        Microsoft::WRL::ComPtr<ISelectionItemProvider> unavailSelect;
        Check(SUCCEEDED(unavailableRow.As(&unavailInvoke)) && SUCCEEDED(unavailableRow.As(&unavailSelect)),
              "unavailable row implements Invoke and SelectionItem");
        Check(unavailInvoke->Invoke() == UIA_E_ELEMENTNOTENABLED,
              "Invoke on disabled row returns UIA_E_ELEMENTNOTENABLED");
        Check(unavailSelect->Select() == UIA_E_ELEMENTNOTENABLED,
              "Select on disabled row returns UIA_E_ELEMENTNOTENABLED");
    }

    // 2. ElementProviderFromPoint hits toggle and rows
    UiaRect toggleRect{};
    Check(SUCCEEDED(expandedChildren[0]->get_BoundingRectangle(&toggleRect)), "toggle rect queried");
    Microsoft::WRL::ComPtr<IRawElementProviderFragment> hitToggle;
    Check(SUCCEEDED(root->ElementProviderFromPoint(toggleRect.left + toggleRect.width / 2.0,
                                                   toggleRect.top + toggleRect.height / 2.0, &hitToggle)) &&
              hitToggle != nullptr,
          "ElementProviderFromPoint hits collapse toggle");
    Check(GetRuntimeIdVector(hitToggle.Get()) == ExpectedChildRuntimeId(ffui::UiaSidebarToggleRuntimeId()),
          "ElementProviderFromPoint returned collapse toggle runtime ID");

    UiaRect searchRect{};
    Check(SUCCEEDED(searchRow->get_BoundingRectangle(&searchRect)), "search row rect queried");
    Microsoft::WRL::ComPtr<IRawElementProviderFragment> hitSearch;
    Check(SUCCEEDED(root->ElementProviderFromPoint(searchRect.left + searchRect.width / 2.0,
                                                   searchRect.top + searchRect.height / 2.0, &hitSearch)) &&
              hitSearch != nullptr,
          "ElementProviderFromPoint hits Fast Search row");
    Check(GetRuntimeIdVector(hitSearch.Get()) == GetRuntimeIdVector(searchRow.Get()),
          "ElementProviderFromPoint returned exact Fast Search row");

    // 3. Focus routing (SetFocus + GetFocus)
    Check(SUCCEEDED(searchRow->SetFocus()), "SetFocus on Fast Search row succeeds");
    Microsoft::WRL::ComPtr<IRawElementProviderFragment> focusedElem;
    Check(SUCCEEDED(root->GetFocus(&focusedElem)) && focusedElem != nullptr, "GetFocus returns focused row");
    Check(GetRuntimeIdVector(focusedElem.Get()) == GetRuntimeIdVector(searchRow.Get()),
          "GetFocus matches Fast Search row");

    // 4. Invoke & Select & IsSelected routing
    Microsoft::WRL::ComPtr<IInvokeProvider> searchInvoke;
    Microsoft::WRL::ComPtr<ISelectionItemProvider> searchSelItem;
    Microsoft::WRL::ComPtr<ISelectionItemProvider> storageSelItem;
    Check(SUCCEEDED(searchRow.As(&searchInvoke)), "row implements IInvokeProvider");
    Check(SUCCEEDED(searchRow.As(&searchSelItem)), "row implements ISelectionItemProvider");
    Check(SUCCEEDED(storageRow.As(&storageSelItem)), "storage row implements ISelectionItemProvider");

    activations.clear();
    Check(SUCCEEDED(searchInvoke->Invoke()), "Invoke on Fast Search row succeeds");
    Check(activations.size() == 1 && activations[0].isSearch, "Invoke routed to Fast Search activation");

    sidebar->SetActiveWorkspace(ffui::NavigationSidebar::ActiveWorkspace::Search);
    BOOL isSelected = FALSE;
    Check(SUCCEEDED(searchSelItem->get_IsSelected(&isSelected)) && isSelected == TRUE,
          "Fast Search reports IsSelected=TRUE when active");
    Check(SUCCEEDED(storageSelItem->get_IsSelected(&isSelected)) && isSelected == FALSE,
          "Storage Analysis reports IsSelected=FALSE when Search is active");

    SAFEARRAY* selArr = nullptr;
    Check(SUCCEEDED(rootSelection->GetSelection(&selArr)) && selArr != nullptr, "GetSelection succeeds");
    if (selArr != nullptr) {
        LONG lb = 0, ub = -1;
        SafeArrayGetLBound(selArr, 1, &lb);
        SafeArrayGetUBound(selArr, 1, &ub);
        Check(ub - lb + 1 == 1, "GetSelection returns 1 active element");
        IUnknown* selUnk = nullptr;
        Check(SUCCEEDED(SafeArrayGetElement(selArr, &lb, &selUnk)) && selUnk != nullptr,
              "GetSelection SAFEARRAY contains valid IUnknown");
        SafeArrayDestroy(selArr);
        if (selUnk != nullptr) {
            const ULONG remaining = selUnk->Release();
            Check(remaining == 0, "GetSelection SAFEARRAY destruction leaks zero COM references");
        }
    }

    activations.clear();
    Check(SUCCEEDED(storageSelItem->Select()), "Select on Storage Analysis row succeeds");
    Check(activations.size() == 1 && activations[0].isStorage, "Select routed to Storage Analysis activation");

    // 5. Stale element after bookmark removal must NOT retarget BookmarkBeta at the same row index
    Microsoft::WRL::ComPtr<IRawElementProviderSimple> alphaSimple;
    Microsoft::WRL::ComPtr<IInvokeProvider> alphaInvoke;
    Check(SUCCEEDED(bookmarkAlphaRow.As(&alphaSimple)) && SUCCEEDED(bookmarkAlphaRow.As(&alphaInvoke)),
          "BookmarkAlpha QI succeeds");
    workspace.RemoveBookmark(0); // removes BookmarkAlpha; BookmarkBeta shifts into its slot
    sidebar->Refresh();
    HRESULT staleHr = S_OK;
    (void)GetBstrProperty(alphaSimple.Get(), UIA_NamePropertyId, &staleHr);
    Check(staleHr == UIA_E_ELEMENTNOTAVAILABLE,
          "removed bookmark provider returns UIA_E_ELEMENTNOTAVAILABLE (never retargets shifted row)");
    Check(alphaInvoke->Invoke() == UIA_E_ELEMENTNOTAVAILABLE,
          "Invoke on removed bookmark provider returns UIA_E_ELEMENTNOTAVAILABLE");

    // 6. Collapse / Expand transition + collapsed rail buttons
    Check(SUCCEEDED(toggleInvoke->Invoke()), "Invoke Collapse navigation succeeds");
    Check(sidebar->IsCollapsed(), "sidebar transitioned to collapsed state");

    // Old expanded elements must now be stale
    Check(toggleInvoke->Invoke() == UIA_E_ELEMENTNOTAVAILABLE,
          "expanded collapse toggle is stale after collapsing");
    Check(searchInvoke->Invoke() == UIA_E_ELEMENTNOTAVAILABLE,
          "expanded row provider is stale after collapsing");

    auto railChildren = EnumerateChildren(rootFrag.Get());
    Check(railChildren.size() == 4, "collapsed rail exposes exactly 4 buttons");
    const std::wstring expectedRailNames[4] = {
        L"Home", L"Fast Search", L"Storage Analysis", L"Expand navigation"
    };
    for (size_t i = 0; i < railChildren.size() && i < 4; ++i) {
        Microsoft::WRL::ComPtr<IRawElementProviderSimple> rs;
        Check(SUCCEEDED(railChildren[i].As(&rs)), "rail button implements Simple");
        Check(GetIntProperty(rs.Get(), UIA_ControlTypePropertyId) == UIA_ButtonControlTypeId,
              "rail button control type is Button");
        Check(GetBstrProperty(rs.Get(), UIA_NamePropertyId) == expectedRailNames[i],
              "rail button accessible name matches");
        const auto railRid = GetRuntimeIdVector(railChildren[i].Get());
        Check(railRid.size() == 5 && railRid[0] == UiaAppendRuntimeId && railRid[1] == ffui::kUiaNsSidebar &&
                  railRid[2] == 2,
              "rail button runtime ID prepends UiaAppendRuntimeId and uses kUiaNsSidebar");
        UiaRect rr{};
        Check(SUCCEEDED(railChildren[i]->get_BoundingRectangle(&rr)) && rr.width > 0 && rr.height > 0,
              "rail button has non-empty bounding rect");
    }

    // Invoke collapsed Storage rail button
    Microsoft::WRL::ComPtr<IInvokeProvider> railStorageInvoke;
    Check(SUCCEEDED(railChildren[2].As(&railStorageInvoke)), "rail Storage button implements Invoke");
    activations.clear();
    Check(SUCCEEDED(railStorageInvoke->Invoke()), "Invoke on rail Storage succeeds");
    Check(activations.size() == 1 && activations[0].isStorage, "rail Storage Invoke routed to Storage Analysis");

    // Invoke Expand navigation rail button
    Microsoft::WRL::ComPtr<IInvokeProvider> railExpandInvoke;
    Check(SUCCEEDED(railChildren[3].As(&railExpandInvoke)), "rail Expand button implements Invoke");
    Check(SUCCEEDED(railExpandInvoke->Invoke()), "Invoke on rail Expand succeeds");
    Check(!sidebar->IsCollapsed(), "sidebar transitioned back to expanded state");
    Check(railExpandInvoke->Invoke() == UIA_E_ELEMENTNOTAVAILABLE,
          "collapsed rail button is stale after expanding");

    // 7. Teardown lifetime safety
    auto postExpandChildren = EnumerateChildren(rootFrag.Get());
    Check(!postExpandChildren.empty(), "post-expand children available");
    Microsoft::WRL::ComPtr<IRawElementProviderFragment> heldChild = postExpandChildren[0];
    Microsoft::WRL::ComPtr<IInvokeProvider> heldChildInvoke;
    Check(SUCCEEDED(heldChild.As(&heldChildInvoke)), "held child QI Invoke");

    sidebar.reset();
    DestroyWindow(host);

    VARIANT zombieProp{};
    VariantInit(&zombieProp);
    Check(rootSimple->GetPropertyValue(UIA_NamePropertyId, &zombieProp) == UIA_E_ELEMENTNOTAVAILABLE,
          "destroyed root GetPropertyValue returns UIA_E_ELEMENTNOTAVAILABLE");
    VariantClear(&zombieProp);

    Microsoft::WRL::ComPtr<IRawElementProviderFragment> zombieNav;
    Check(rootFrag->Navigate(NavigateDirection_FirstChild, &zombieNav) == UIA_E_ELEMENTNOTAVAILABLE,
          "destroyed root Navigate returns UIA_E_ELEMENTNOTAVAILABLE");
    Check(root->GetFocus(&zombieNav) == UIA_E_ELEMENTNOTAVAILABLE,
          "destroyed root GetFocus returns UIA_E_ELEMENTNOTAVAILABLE");
    Check(heldChildInvoke->Invoke() == UIA_E_ELEMENTNOTAVAILABLE,
          "destroyed child Invoke returns UIA_E_ELEMENTNOTAVAILABLE");

    CoUninitialize();
    if (fftest::FailureCount() > 0) {
        std::cerr << fftest::FailureCount() << " failure(s)\n";
        return 1;
    }
    return 0;
}
