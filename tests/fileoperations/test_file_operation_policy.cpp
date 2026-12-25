#include "FileOperationPolicy.h"
#include "ConflictDialog.h"
#include "ExtendedPath.h"
#include "OleDragDrop.h"

#include <cstdlib>
#include <chrono>
#include <iostream>
#include <shlobj.h>
#include <sherrors.h>
#include <unordered_set>
#include <thread>
#include <windows.h>
#include <shellapi.h>
#include "../TestSupport.h"

using namespace fftest;


int main() {
    using namespace ffui;
    const std::vector<ReplacementTarget> replacement{{L"D:\\incoming.txt", L"C:\\target\\replace.txt"}};
    const std::vector<ReversiblePath> disjoint{{L"D:\\first.txt", L"C:\\target\\first.txt", {}}};
    const std::vector<ReversiblePath> overlapping{{L"D:\\first.txt", L"C:\\target\\replace.txt", {}}};
    const std::vector<ReversiblePath> unnamed{{L"D:\\first.txt", L"", {}}};
    Check(EvaluateReplacementSafety(0, false, {}, replacement) == ReplacementSafety::Safe,
          "replacement-only request can execute");
    Check(EvaluateReplacementSafety(1, false, disjoint, replacement) == ReplacementSafety::Safe,
          "verified disjoint ordinary result permits replacement");
    Check(EvaluateReplacementSafety(1, false, overlapping, replacement) == ReplacementSafety::Overlap,
          "verified overlapping ordinary result blocks replacement");
    Check(EvaluateReplacementSafety(2, false, disjoint, replacement) == ReplacementSafety::Incomplete,
          "missing root result cannot establish replacement safety");
    Check(EvaluateReplacementSafety(1, true, disjoint, replacement) == ReplacementSafety::Incomplete,
          "failed ordinary item cannot establish replacement safety");
    Check(EvaluateReplacementSafety(1, false, unnamed, replacement) == ReplacementSafety::Incomplete,
          "unnamed ordinary result cannot establish replacement safety");
    Check(EvaluateReplacementSafety(0, false, {}, {{L"D:\\incoming.txt", L""}}) == ReplacementSafety::Incomplete,
          "unnamed replacement cannot establish safety");
    std::vector<ReversiblePath> manyOrdinary;
    std::vector<ReplacementTarget> manyReplacements;
    for (int index = 0; index < 1000; ++index) {
        manyOrdinary.push_back({L"", L"C:\\target\\ordinary-" + std::to_wstring(index), {}});
        manyReplacements.push_back({L"", L"C:\\target\\replacement-" + std::to_wstring(index)});
    }
    const auto safetyStart = std::chrono::steady_clock::now();
    Check(EvaluateReplacementSafety(manyOrdinary.size(), false, manyOrdinary, manyReplacements) == ReplacementSafety::Safe,
          "large disjoint mixed request retains all approved replacements");
    std::cout << "mixed path safety 1000x1000 ms=" <<
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - safetyStart).count() << '\n';
    manyReplacements.back().destination = manyOrdinary[500].resultingPath + L"\\child";
    Check(EvaluateReplacementSafety(manyOrdinary.size(), false, manyOrdinary, manyReplacements) == ReplacementSafety::Overlap,
          "large mixed request catches an overlapping ancestor near its end");
    for (int index = 1000; index < 4096; ++index) {
        manyOrdinary.push_back({L"", L"C:\\target\\ordinary-" + std::to_wstring(index), {}});
        manyReplacements.push_back({L"", L"C:\\target\\replacement-" + std::to_wstring(index)});
    }
    manyReplacements[999].destination = L"C:\\target\\replacement-999";
    const auto largerSafetyStart = std::chrono::steady_clock::now();
    Check(EvaluateReplacementSafety(manyOrdinary.size(), false, manyOrdinary, manyReplacements) == ReplacementSafety::Safe,
          "4096 by 4096 disjoint mixed request stays correct");
    std::cout << "mixed path safety 4096x4096 ms=" <<
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - largerSafetyStart).count() << '\n';
    for (const auto& pair : std::vector<std::pair<std::wstring, std::wstring>>{
             {L"C:\\Target\\first.txt", L"c:\\target\\FIRST.txt"},
             {L"C:\\Target\\Folder", L"C:\\Target\\Folder\\child.txt"},
             {L"C:\\Target\\Folder\\child.txt", L"C:\\Target\\Folder"},
             {L"\\\\?\\C:\\Target\\first.txt", L"C:\\Target\\first.txt"},
             {L"\\\\?\\UNC\\server\\share\\Folder", L"\\\\server\\share\\Folder\\child"},
             {L"\\\\?\\unc\\server\\share\\Folder", L"\\\\server\\share\\Folder\\child"},
             {L"\\\\?\\UnC\\server\\share\\Folder", L"\\\\server\\share\\Folder"},
             {L"C:/Target/Folder/../first.txt", L"C:\\Target\\first.txt"},
             {L"C:\\Target\\Folder\\", L"C:\\Target\\Folder"},
             {L"", L"C:\\Target\\first.txt"}}) {
        Check(TransferPathsOverlap(pair.first, pair.second), "replacement intersects actual ordinary result namespace");
    }
    for (const auto& pair : std::vector<std::pair<std::wstring, std::wstring>>{
             {L"C:\\Target\\Folder", L"C:\\Target\\Folder2\\child"},
             {L"C:\\Target\\first.txt", L"C:\\Target\\first.txt.bak"},
             {L"C:\\Target\\first.txt", L"D:\\Target\\first.txt"},
             {L"C:\\Target\\one.txt", L"C:\\Target\\two.txt"}}) {
        Check(!TransferPathsOverlap(pair.first, pair.second), "unrelated replacement namespace remains allowed");
    }
    const std::vector<std::wstring> namespaceCases{
        L"C:\\root", L"c:\\ROOT\\child", L"C:\\root-zzz", L"C:\\root\\child.txt",
        L"C:\\root\\child.txt.bak", L"C:/root/leaf/../child", L"D:\\root",
        L"\\\\?\\unc\\server\\share\\folder", L"\\\\server\\share\\folder\\nested",
        L"C:\\root\\\u4e2d\u6587", L"C:\\root\\\u4e2d\u6587\\child"};
    for (const auto& ordinary : namespaceCases) {
        for (const auto& destination : namespaceCases) {
            const auto actual = EvaluateReplacementSafety(1, false, {{L"", ordinary, {}}}, {{L"", destination}});
            const auto expected = TransferPathsOverlap(ordinary, destination) ? ReplacementSafety::Overlap : ReplacementSafety::Safe;
            Check(actual == expected, "indexed safety matches direct namespace relationship");
        }
    }
    Check(EvaluateReplacementSafety(2, false, {{L"", L"C:\\x-zzz", {}}, {L"", L"C:\\x\\child", {}}},
          {{L"", L"C:\\x"}}) == ReplacementSafety::Overlap,
          "sibling prefix does not hide an ordinary descendant in sorted order");
    Check(IsRequestedCancellationFailure(static_cast<std::int32_t>(HRESULT_FROM_WIN32(ERROR_CANCELLED)), true),
          "requested Win32 cancellation is not an IO failure");
    Check(IsRequestedCancellationFailure(static_cast<std::int32_t>(COPYENGINE_E_USER_CANCELLED), true),
          "requested Shell user cancellation is not an IO failure");
    for (const auto error : {HRESULT_FROM_WIN32(ERROR_CANCELLED), COPYENGINE_E_USER_CANCELLED}) {
        Check(!IsRequestedCancellationFailure(static_cast<std::int32_t>(error), false),
              "unrequested cancellation result is retained for diagnosis");
    }
    for (const auto error : {E_ACCESSDENIED, HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION),
                             HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED), COPYENGINE_E_CANCELLED, E_ABORT, E_FAIL}) {
        Check(!IsRequestedCancellationFailure(static_cast<std::int32_t>(error), true),
              "genuine or ambiguous error survives concurrent cancellation");
    }

    Check(SUCCEEDED(OleInitialize(nullptr)), "OLE initialization failed");
    std::wstring reason;
    Check(IsValidFileName(L"quarterly report.txt", &reason), "valid name rejected");
    Check(!IsValidFileName(L"bad?.txt", &reason) && !reason.empty(), "reserved character accepted");
    Check(!IsValidFileName(L"CON.txt", &reason), "device name accepted");
    Check(!IsValidFileName(L"trailing. ", &reason), "trailing space accepted");
    Check(IsValidFileName(std::wstring(255, L'a'), &reason), "maximum Windows component length rejected");
    Check(!IsValidFileName(std::wstring(256, L'a'), &reason), "overlong Windows component accepted");

    std::unordered_set<std::wstring> occupied{L"D:\\target\\file.txt", L"D:\\target\\file (2).txt"};
    const auto exists = [&](const std::wstring& path) { return occupied.contains(path); };
    Check(GenerateKeepBothName(L"D:\\target", L"file.txt", exists) == L"file (3).txt", "keep-both suffix wrong");

    int prompts = 0;
    const auto plan = BuildTransferPlan({L"C:\\source\\file.txt", L"C:\\source\\other.txt"}, L"D:\\target", exists,
        [&](const std::wstring&, const std::wstring&) {
            ++prompts;
            return ConflictDecision{ConflictChoice::KeepBoth, true};
        });
    Check(plan && plan->size() == 2 && (*plan)[0].destinationName == L"file (3).txt", "keep-both plan wrong");
    Check(prompts == 1, "apply-to-all prompted more than once");

    int externalReplacePrompts = 0;
    const auto externalReplace = BuildTransferPlan({L"C:\\source\\file.txt"}, L"D:\\target", exists,
        [&](const std::wstring&, const std::wstring&) {
            ++externalReplacePrompts;
            return ConflictDecision{ConflictChoice::Replace, false};
        });
    Check(externalReplace && externalReplace->size() == 1 &&
              (*externalReplace)[0].destinationName.empty() &&
              (*externalReplace)[0].replacesExisting && externalReplacePrompts == 1,
          "Replace still applies to an existing destination item");

    occupied.insert(L"D:\\target\\other.txt");
    prompts = 0;
    const auto skipped = BuildTransferPlan({L"C:\\source\\file.txt", L"C:\\source\\other.txt"}, L"D:\\target", exists,
        [&](const std::wstring&, const std::wstring&) {
            ++prompts;
            return ConflictDecision{ConflictChoice::Skip, true};
        });
    Check(skipped && skipped->empty() && prompts == 1, "skip/apply-all plan wrong");

    int duplicatePrompts = 0;
    const auto duplicateNames = BuildTransferPlan(
        {L"C:\\source-a\\duplicate.txt", L"C:\\source-b\\duplicate.txt"}, L"D:\\target",
        [](const std::wstring&) { return false; },
        [&](const std::wstring&, const std::wstring&) {
            ++duplicatePrompts;
            return ConflictDecision{ConflictChoice::KeepBoth, false};
        });
    Check(duplicateNames && duplicateNames->size() == 2 &&
              (*duplicateNames)[0].destinationName.empty() &&
              (*duplicateNames)[1].destinationName == L"duplicate (2).txt" &&
              duplicatePrompts == 1,
          "duplicate source names were not assigned distinct destinations");

    int duplicateReplacePrompts = 0;
    const auto duplicateReplace = BuildTransferPlan(
        {L"C:\\source-a\\duplicate.txt", L"C:\\source-b\\duplicate.txt"}, L"D:\\target",
        [](const std::wstring&) { return false; },
        [&](const std::wstring&, const std::wstring&) {
            ++duplicateReplacePrompts;
            return ConflictDecision{ConflictChoice::Replace, true};
        });
    Check(duplicateReplace && duplicateReplace->size() == 2 &&
              (*duplicateReplace)[0].destinationName.empty() &&
              !(*duplicateReplace)[0].replacesExisting &&
              (*duplicateReplace)[1].destinationName == L"duplicate (2).txt" &&
              !(*duplicateReplace)[1].replacesExisting && duplicateReplacePrompts == 1,
          "Replace cannot overwrite an earlier item in the same transfer batch");

    int unicodeCasePrompts = 0;
    const auto unicodeCaseNames = BuildTransferPlan(
        {L"C:\\source-a\\é.txt", L"C:\\source-b\\É.txt"}, L"D:\\target",
        [](const std::wstring&) { return false; },
        [&](const std::wstring&, const std::wstring&) {
            ++unicodeCasePrompts;
            return ConflictDecision{ConflictChoice::KeepBoth, false};
        });
    Check(unicodeCaseNames && unicodeCaseNames->size() == 2 &&
              (*unicodeCaseNames)[0].destinationName.empty() &&
              (*unicodeCaseNames)[1].destinationName == L"É (2).txt" &&
              unicodeCasePrompts == 1,
          "Unicode case-variant source names were assigned distinct destinations");

    // complete-ole-drag-source-move-effect 3.1/3.2: only a MOVE whose sources
    // still exist is completed by the source (Recycle-Bin delete); a target
    // that moved the files itself, and every COPY/LINK, leaves sources alone.
    {
        const std::vector<std::wstring> dragSources{L"C:\\source\\one.txt", L"C:\\source\\two.txt"};
        const auto allExist = [](const std::wstring&) { return true; };
        const auto noneExist = [](const std::wstring&) { return false; };
        Check(SourcePathsToDeleteAfterDrag(DROPEFFECT_MOVE, dragSources, allExist) == dragSources,
              "a target that copied then reported MOVE leaves sources to delete");
        Check(SourcePathsToDeleteAfterDrag(DROPEFFECT_MOVE, dragSources, noneExist).empty(),
              "a target that already moved the files is not double-deleted");
        Check(SourcePathsToDeleteAfterDrag(DROPEFFECT_COPY, dragSources, allExist).empty(),
              "copy drag-out never deletes sources");
        Check(SourcePathsToDeleteAfterDrag(DROPEFFECT_LINK, dragSources, allExist).empty(),
              "link drag-out never deletes sources");
        const auto partialDelete = SourcePathsToDeleteAfterDrag(DROPEFFECT_MOVE, dragSources,
            [](const std::wstring& path) { return path == L"C:\\source\\one.txt"; });
        Check(partialDelete.size() == 1 && partialDelete.front() == L"C:\\source\\one.txt",
              "only sources still present after the drag are deleted");
    }

    // complete-ole-drag-source-move-effect 3.3: intra-batch .lnk reservation.
    {
        const auto noFiles = [](const std::wstring&) { return false; };
        const auto links = BuildLinkPlan({L"D:\\a\\report.txt", L"E:\\b\\report.txt"}, L"C:\\links", noFiles);
        Check(links.size() == 2 && links[0].destinationName == L"report.txt.lnk" &&
              links[1].destinationName == L"report.txt (2).lnk",
              "two same-basename link sources received distinct .lnk names");
        const auto occupiedLink = [](const std::wstring& path) { return path == L"C:\\links\\report.txt.lnk"; };
        const auto reserved = BuildLinkPlan({L"D:\\a\\report.txt", L"E:\\b\\report.txt"}, L"C:\\links", occupiedLink);
        Check(reserved.size() == 2 && reserved[0].destinationName == L"report.txt (2).lnk" &&
              reserved[1].destinationName == L"report.txt (3).lnk",
              "link planning reserves names within the batch and against disk");
    }

    OperationHistory history;
    history.PushRename(L"C:\\old.txt", L"C:\\new.txt");
    history.PushMove({{L"C:\\one.txt", L"D:\\one.txt"}});
    Check(history.Size() == 2, "history size wrong");
    const auto move = history.Pop();
    Check(move && move->kind == ReversibleOperationKind::Move, "history is not LIFO");
    const auto rename = history.Pop();
    Check(rename && rename->kind == ReversibleOperationKind::Rename && history.Empty(), "rename history wrong");

    Check(ResolveConflictIncomingDisplayName(
              L"C:\\$Recycle.Bin\\S-1-5-21-1000\\$R7A8B9C.txt", L"D:\\Docs\\report.txt") == L"report.txt",
          "Recycle Bin backing $R filename displays the restored target filename");
    Check(ResolveConflictIncomingDisplayName(
              L"\\\\?\\c:\\$recycle.bin\\S-1-5-21-1000\\$rabcdef", L"C:\\Docs\\notes") == L"notes",
          "extended-length Recycle Bin backing path displays the restored target filename");
    Check(ResolveConflictIncomingDisplayName(
              L"C:\\source\\kept (2).txt", L"D:\\target\\kept.txt") == L"kept (2).txt",
          "non-Recycle-Bin move undo retains actual incoming filename");
    Check(ResolveConflictIncomingDisplayName(
              L"C:\\normal\\$Rnotbin.txt", L"D:\\target\\other.txt") == L"$Rnotbin.txt",
          "regular $R filename outside $Recycle.Bin is preserved");

    std::thread dialogDriver([] {
        HWND dialog = nullptr;
        for (int attempt = 0; attempt < 100 && dialog == nullptr; ++attempt) {
            const HWND candidate = FindWindowW(L"FastFilesConflictDialog", nullptr);
            if (candidate != nullptr && IsWindowVisible(candidate) &&
                GetDlgItem(candidate, 1004) != nullptr && GetDlgItem(candidate, 1003) != nullptr) {
                dialog = candidate;
            } else {
                Sleep(10);
            }
        }
        Check(dialog != nullptr, "conflict dialog did not appear");
        SendMessageW(GetDlgItem(dialog, 1004), BM_SETCHECK, BST_CHECKED, 0);
        PostMessageW(dialog, WM_COMMAND, 1003, 0);
    });
    const auto dialogDecision = ShowConflictDialog(GetDesktopWindow(), L"C:\\source\\file.txt", L"D:\\target\\file.txt");
    dialogDriver.join();
    Check(dialogDecision.choice == ConflictChoice::KeepBoth && dialogDecision.applyToAllRemaining,
          "custom conflict dialog result wrong");

    {
        const std::filesystem::path longBase = UniqueTempDir(L"conflict-long");
        std::wstring deepDir = ExtendedLengthPath(longBase.wstring());
        std::vector<std::wstring> createdDirs{deepDir};
        const std::wstring segment(55, L'c');
        for (int depth = 0; depth < 5; ++depth) {
            deepDir += L"\\" + segment;
            Check(CreateDirectoryW(deepDir.c_str(), nullptr) != FALSE, "create deep conflict fixture segment");
            createdDirs.push_back(deepDir);
        }
        const std::wstring deepRecycleParent = deepDir + L"\\$Recycle.Bin";
        const std::wstring deepRecycleSid = deepRecycleParent + L"\\S-1-5-21-999";
        Check(CreateDirectoryW(deepRecycleParent.c_str(), nullptr) != FALSE &&
                  CreateDirectoryW(deepRecycleSid.c_str(), nullptr) != FALSE,
              "create deep simulated Recycle.Bin hierarchy");
        createdDirs.push_back(deepRecycleParent);
        createdDirs.push_back(deepRecycleSid);

        const std::wstring deepRecycledFile = deepRecycleSid + L"\\$R123456.txt";
        const std::wstring deepDestFile = deepDir + L"\\restored-long.txt";
        auto writeExtended = [](const std::wstring& extFile, const char* bytes, DWORD len) {
            HANDLE h = CreateFileW(extFile.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
            Check(h != INVALID_HANDLE_VALUE, "create deep conflict file");
            if (h != INVALID_HANDLE_VALUE) {
                DWORD written = 0;
                WriteFile(h, bytes, len, &written, nullptr);
                CloseHandle(h);
            }
        };
        writeExtended(deepRecycledFile, "recycled-long-21bytes", 21);
        writeExtended(deepDestFile, "existing-13by", 13);
        Check(StripExtendedLengthPrefix(deepDestFile).size() > 260, "conflict dialog fixture exceeds MAX_PATH");

        std::vector<std::wstring> staticLabels;
        std::thread longDialogDriver([&staticLabels] {
            HWND dialog = nullptr;
            for (int attempt = 0; attempt < 100 && dialog == nullptr; ++attempt) {
                const HWND candidate = FindWindowW(L"FastFilesConflictDialog", nullptr);
                if (candidate != nullptr && IsWindowVisible(candidate) &&
                    GetDlgItem(candidate, 1002) != nullptr) {
                    dialog = candidate;
                } else {
                    Sleep(10);
                }
            }
            Check(dialog != nullptr, "long-path conflict dialog appeared");
            if (dialog != nullptr) {
                for (HWND child = FindWindowExW(dialog, nullptr, L"STATIC", nullptr);
                     child != nullptr;
                     child = FindWindowExW(dialog, child, L"STATIC", nullptr)) {
                    wchar_t text[512]{};
                    GetWindowTextW(child, text, static_cast<int>(std::size(text)));
                    staticLabels.emplace_back(text);
                }
                PostMessageW(dialog, WM_COMMAND, 1002, 0);
            }
        });
        const auto longDecision = ShowConflictDialog(
            GetDesktopWindow(), StripExtendedLengthPrefix(deepRecycledFile), StripExtendedLengthPrefix(deepDestFile));
        longDialogDriver.join();
        Check(longDecision.choice == ConflictChoice::Skip && !longDecision.applyToAllRemaining,
              "long-path conflict dialog Skip returned cleanly");
        bool saw21Bytes = false;
        bool saw13Bytes = false;
        bool sawSizeUnknown = false;
        bool sawMangledRName = false;
        int restoredNameCount = 0;
        for (const auto& label : staticLabels) {
            if (label.find(L"21 B") != std::wstring::npos) saw21Bytes = true;
            if (label.find(L"13 B") != std::wstring::npos) saw13Bytes = true;
            if (label.find(L"Size unknown") != std::wstring::npos) sawSizeUnknown = true;
            if (label.find(L"$R123456") != std::wstring::npos) sawMangledRName = true;
            if (label == L"restored-long.txt") ++restoredNameCount;
        }
        Check(saw21Bytes && saw13Bytes && !sawSizeUnknown,
              "ConflictDialog resolves file sizes past MAX_PATH without Size unknown");
        Check(restoredNameCount == 2 && !sawMangledRName,
              "ConflictDialog renders restored filename on both columns instead of $R mangled name");

        DeleteFileW(deepRecycledFile.c_str());
        DeleteFileW(deepDestFile.c_str());
        for (auto it = createdDirs.rbegin(); it != createdDirs.rend(); ++it) {
            RemoveDirectoryW(it->c_str());
        }
    }

    IDataObject* dataObject = nullptr;
    Check(SUCCEEDED(CreateFileDataObject({L"C:\\source\\one.txt", L"C:\\source\\two.txt"}, &dataObject)),
          "CF_HDROP data object creation failed");
    FORMATETC format{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM medium{};
    Check(SUCCEEDED(dataObject->GetData(&format, &medium)), "CF_HDROP extraction failed");
    const HDROP drop = static_cast<HDROP>(GlobalLock(medium.hGlobal));
    Check(drop != nullptr && DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0) == 2, "CF_HDROP path count wrong");
    GlobalUnlock(medium.hGlobal);
    ReleaseStgMedium(&medium);

    // complete-ole-drag-source-move-effect D1/D2: preferred-effect advertising
    // and the performed-effect round trip on the source's own data object.
    IDataObject* effectObject = nullptr;
    Check(SUCCEEDED(CreateFileDataObject({L"C:\\source\\one.txt"}, DROPEFFECT_COPY, &effectObject)),
          "data object with a preferred effect was not created");
    if (effectObject != nullptr) {
        const UINT preferredFormat = RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);
        FORMATETC preferred{static_cast<CLIPFORMAT>(preferredFormat), nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        STGMEDIUM preferredMedium{};
        DWORD preferredValue = 0;
        const bool advertised = SUCCEEDED(effectObject->GetData(&preferred, &preferredMedium)) &&
                                preferredMedium.hGlobal != nullptr;
        if (advertised) {
            void* data = GlobalLock(preferredMedium.hGlobal);
            if (data != nullptr) {
                preferredValue = *static_cast<const DWORD*>(data);
                GlobalUnlock(preferredMedium.hGlobal);
            }
            ReleaseStgMedium(&preferredMedium);
        }
        Check(advertised && preferredValue == DROPEFFECT_COPY,
              "the preferred drop effect is advertised on the data object");

        HGLOBAL performedStorage = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD));
        Check(performedStorage != nullptr, "performed-effect fixture allocation failed");
        if (performedStorage != nullptr) {
            auto* value = static_cast<DWORD*>(GlobalLock(performedStorage));
            Check(value != nullptr, "performed-effect fixture lock failed");
            if (value != nullptr) {
                *value = DROPEFFECT_MOVE;
                GlobalUnlock(performedStorage);
            }
            const UINT performedFormat = RegisterClipboardFormatW(CFSTR_PERFORMEDDROPEFFECT);
            FORMATETC performed{static_cast<CLIPFORMAT>(performedFormat), nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
            STGMEDIUM performedMedium{};
            performedMedium.tymed = TYMED_HGLOBAL;
            performedMedium.hGlobal = performedStorage;
            performedMedium.pUnkForRelease = nullptr;
            Check(SUCCEEDED(effectObject->SetData(&performed, &performedMedium, TRUE)),
                  "the data object did not accept the target's performed drop effect");
            Check(PerformedDropEffectFromDataObject(effectObject) == std::optional<DWORD>(DROPEFFECT_MOVE),
                  "the performed drop effect was not read back from the data object");
            // Explicit DROPEFFECT_NONE must be distinguished from absent (std::nullopt).
            HGLOBAL noneStorage = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD));
            if (noneStorage != nullptr) {
                auto* noneVal = static_cast<DWORD*>(GlobalLock(noneStorage));
                if (noneVal != nullptr) {
                    *noneVal = DROPEFFECT_NONE;
                    GlobalUnlock(noneStorage);
                }
                STGMEDIUM noneMedium{};
                noneMedium.tymed = TYMED_HGLOBAL;
                noneMedium.hGlobal = noneStorage;
                Check(SUCCEEDED(effectObject->SetData(&performed, &noneMedium, TRUE)),
                      "SetData must accept explicit DROPEFFECT_NONE");
                const auto parsedNone = PerformedDropEffectFromDataObject(effectObject);
                Check(parsedNone.has_value() && *parsedNone == DROPEFFECT_NONE,
                      "explicit DROPEFFECT_NONE must return optional(DROPEFFECT_NONE), not nullopt");
            }
        }
        effectObject->Release();
    }
    // Absent performed drop effect returns std::nullopt; CFSTR_LOGICALPERFORMEDDROPEFFECT works as fallback.
    IDataObject* logicalObj = nullptr;
    if (SUCCEEDED(CreateFileDataObject({L"C:\\one.txt"}, &logicalObj))) {
        Check(!PerformedDropEffectFromDataObject(logicalObj).has_value(),
              "fresh data object must return std::nullopt for PerformedDropEffectFromDataObject");
        HGLOBAL logicalStorage = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD));
        if (logicalStorage != nullptr) {
            auto* val = static_cast<DWORD*>(GlobalLock(logicalStorage));
            if (val != nullptr) {
                *val = DROPEFFECT_COPY;
                GlobalUnlock(logicalStorage);
            }
            const UINT logicalFmt = RegisterClipboardFormatW(CFSTR_LOGICALPERFORMEDDROPEFFECT);
            FORMATETC logicalFe{static_cast<CLIPFORMAT>(logicalFmt), nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
            STGMEDIUM logicalMedium{};
            logicalMedium.tymed = TYMED_HGLOBAL;
            logicalMedium.hGlobal = logicalStorage;
            Check(SUCCEEDED(logicalObj->SetData(&logicalFe, &logicalMedium, TRUE)),
                  "FileDataObject::SetData must accept CFSTR_LOGICALPERFORMEDDROPEFFECT");
            Check(PerformedDropEffectFromDataObject(logicalObj) == std::optional<DWORD>(DROPEFFECT_COPY),
                  "PerformedDropEffectFromDataObject must fall back to CFSTR_LOGICALPERFORMEDDROPEFFECT");
        }
        logicalObj->Release();
    }
    // SetPerformedDropEffect round-trip for optimized/async move (PERFORMED=NONE + LOGICAL=MOVE)
    // and invalid-input rejection.
    Check(!SetPerformedDropEffect(nullptr, DROPEFFECT_MOVE, DROPEFFECT_MOVE),
          "SetPerformedDropEffect must reject null IDataObject");
    IDataObject* asyncMoveObj = nullptr;
    if (SUCCEEDED(CreateFileDataObject({L"C:\\async_move.txt"}, &asyncMoveObj))) {
        Check(SetPerformedDropEffect(asyncMoveObj, DROPEFFECT_NONE, DROPEFFECT_MOVE),
              "SetPerformedDropEffect must publish DROPEFFECT_NONE + logical DROPEFFECT_MOVE");
        const auto performed = PerformedDropEffectFromDataObject(asyncMoveObj);
        Check(performed.has_value() && *performed == DROPEFFECT_NONE,
              "PerformedDropEffectFromDataObject must preserve DROPEFFECT_NONE after SetPerformedDropEffect");

        const UINT logicalFmt = RegisterClipboardFormatW(CFSTR_LOGICALPERFORMEDDROPEFFECT);
        FORMATETC logicalFe{static_cast<CLIPFORMAT>(logicalFmt), nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        STGMEDIUM logicalMedium{};
        Check(SUCCEEDED(asyncMoveObj->GetData(&logicalFe, &logicalMedium)) &&
                  logicalMedium.tymed == TYMED_HGLOBAL && logicalMedium.hGlobal != nullptr,
              "SetPerformedDropEffect must populate CFSTR_LOGICALPERFORMEDDROPEFFECT when logicalEffect != DROPEFFECT_NONE");
        if (logicalMedium.hGlobal != nullptr) {
            if (const auto* val = static_cast<const DWORD*>(GlobalLock(logicalMedium.hGlobal))) {
                Check(*val == DROPEFFECT_MOVE,
                      "CFSTR_LOGICALPERFORMEDDROPEFFECT must round-trip DROPEFFECT_MOVE");
                GlobalUnlock(logicalMedium.hGlobal);
            }
            ReleaseStgMedium(&logicalMedium);
        }
        asyncMoveObj->Release();
    }
    Check(DetermineDropEffect(0, DROPEFFECT_COPY | DROPEFFECT_MOVE, {}, L"C:\\target") == DROPEFFECT_NONE,
          "empty source list must produce DROPEFFECT_NONE");
    Check(DetermineDropEffect(MK_CONTROL, DROPEFFECT_COPY | DROPEFFECT_MOVE, {L"C:\\one.txt"}, L"") == DROPEFFECT_NONE,
          "Ctrl modifier over empty destination must still produce DROPEFFECT_NONE");
    Check(DetermineDropEffect(MK_SHIFT, DROPEFFECT_COPY | DROPEFFECT_MOVE, {L"C:\\one.txt"}, L"") == DROPEFFECT_NONE,
          "Shift modifier over empty destination must still produce DROPEFFECT_NONE");
    Check(DetermineDropEffect(0, DROPEFFECT_COPY | DROPEFFECT_MOVE, {L"C:\\one.txt"}, L"C:\\target") == DROPEFFECT_MOVE,
          "same-volume default drag effect wrong");
    Check(DetermineDropEffect(0, DROPEFFECT_COPY | DROPEFFECT_MOVE, {L"C:\\one.txt"}, L"D:\\target") == DROPEFFECT_COPY,
          "cross-volume default drag effect wrong");
    Check(DetermineDropEffect(MK_CONTROL | MK_SHIFT, DROPEFFECT_LINK, {L"C:\\one.txt"}, L"C:\\target") == DROPEFFECT_LINK,
          "Ctrl+Shift link drag effect wrong");

    bool dropCalled = false;
    IDropTarget* dropTarget = nullptr;
    Check(SUCCEEDED(CreateFileDropTarget([](POINTL) { return std::wstring(L"C:\\target"); },
        [&](std::vector<std::wstring> paths, DWORD effect, std::wstring destination) {
            // stabilize-live-uia-e2e: the executed destination must be the
            // drop-point destination, not a re-derived active-pane path.
            dropCalled = paths.size() == 2 && effect == DROPEFFECT_MOVE && destination == L"C:\\target";
        }, &dropTarget)), "drop target creation failed");
    DWORD effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
    POINTL point{};
    Check(SUCCEEDED(dropTarget->DragEnter(dataObject, 0, point, &effect)) && effect == DROPEFFECT_MOVE,
          "drop target DragEnter negotiation failed");
    effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
    Check(SUCCEEDED(dropTarget->Drop(dataObject, 0, point, &effect)) && dropCalled,
          "drop target did not extract and route CF_HDROP");
    dropTarget->Release();
    dataObject->Release();

    std::cout << "file operation policy tests passed\n";
    OleUninitialize();
    return fftest::FailureCount();
}
