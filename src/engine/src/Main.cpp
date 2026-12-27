// FastFilesEngine: the unprivileged, per-logon-session index owner.
//
// Manages the privileged connection to FastFilesIndexSvc (connect,
// handshake, heartbeat, reconnect, degrade), serves FastFiles (UI) clients
// over a same-privilege control pipe, and provides the degraded-mode
// (unprivileged FindFirstFileEx + ReadDirectoryChangesW) directory
// browsing path Column View falls back to when the privileged path is
// unavailable. Real MFT/USN-backed indexing (index-storage-and-scanning)
// is owned by IndexPipeline/VolumeSessionManager, wired in below. See
// openspec/changes/establish-architecture-foundation and
// openspec/changes/index-storage-and-scanning.
#include <windows.h>
#include <objbase.h>
#include <shlobj.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <cwchar>
#include <iterator>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "ffsetup/PinnedSignatures.h"
#include "ffsetup/ScheduledTaskRegistration.h"
#include "ffprotocol/Diagnostics.h"
#include "ffprotocol/Settings.h"

#include "BackgroundVolumeCrawler.h"
#include "IdleManager.h"
#include "IndexPipeline.h"
#include "PrivilegedConnection.h"
#include "UiServer.h"
#include "VolumeIdentity.h"
#include "VolumeSessionManager.h"

namespace {

std::wstring GetOwnPath() {
    wchar_t path[MAX_PATH * 4];
    const DWORD length = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
    return length == 0 ? L"" : std::wstring(path, length);
}

std::wstring DirectoryOf(const std::wstring& filePath) {
    const size_t lastSlash = filePath.find_last_of(L"\\/");
    return lastSlash == std::wstring::npos ? L"" : filePath.substr(0, lastSlash);
}

// index-storage-and-scanning: the durable SQLite store lives under the
// current user's local (non-roaming) profile -- per-user, per-machine,
// never shared across logon sessions (design.md "Open Questions",
// assumed consistent with the foundation change's per-logon-session
// engine model).
std::string GetIndexDatabasePathUtf8(const std::wstring& dataDirOverride) {
    std::wstring dir = dataDirOverride;
    if (dir.empty()) {
        std::wstring localAppDataRoot;
        std::vector<wchar_t> envBuffer(32768);
        const DWORD envLen = GetEnvironmentVariableW(
            L"LOCALAPPDATA", envBuffer.data(), static_cast<DWORD>(envBuffer.size()));
        if (envLen > 0 && envLen < envBuffer.size()) {
            localAppDataRoot.assign(envBuffer.data(), envLen);
        } else {
            PWSTR localAppData = nullptr;
            if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localAppData)) || localAppData == nullptr) {
                return {};
            }
            localAppDataRoot.assign(localAppData);
            CoTaskMemFree(localAppData);
        }
        std::replace(localAppDataRoot.begin(), localAppDataRoot.end(), L'/', L'\\');
        while (localAppDataRoot.size() > 3 && localAppDataRoot.back() == L'\\') {
            localAppDataRoot.pop_back();
        }
        dir = (!localAppDataRoot.empty() && localAppDataRoot.back() == L'\\')
            ? (localAppDataRoot + L"FastFiles")
            : (localAppDataRoot + L"\\FastFiles");
        SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr); // idempotent; creates parent sandbox dirs if needed
    } else {
        while (dir.size() > 3 && (dir.back() == L'\\' || dir.back() == L'/')) {
            dir.pop_back();
        }
        SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    }

    const std::wstring dbPathWide = (!dir.empty() && (dir.back() == L'\\' || dir.back() == L'/'))
        ? (dir + L"index.db")
        : (dir + L"\\index.db");
    const int utf8Length = WideCharToMultiByte(CP_UTF8, 0, dbPathWide.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (utf8Length <= 0) {
        return {};
    }
    std::string dbPathUtf8(static_cast<size_t>(utf8Length), '\0');
    const int converted = WideCharToMultiByte(CP_UTF8, 0, dbPathWide.c_str(), -1, dbPathUtf8.data(), utf8Length, nullptr, nullptr);
    if (converted <= 0) {
        return {};
    }
    dbPathUtf8.resize(static_cast<size_t>(converted - 1));
    return dbPathUtf8;
}

// Task 1.7's rebuild-from-fresh-scan fallback helper: deletes the database
// file plus its WAL/SHM siblings after a failed integrity check, so the
// next open starts from a clean, empty store that gets rebuilt by a fresh
// scan. The path arrives UTF-8 (Store's portable boundary); convert back
// to wide for the Win32 delete calls -- GetIndexDatabasePathUtf8 produced
// it from a wide path, so the round-trip is lossless.
void DeleteIndexDatabaseFiles(const std::string& dbPathUtf8) {
    const int wideLength = MultiByteToWideChar(CP_UTF8, 0, dbPathUtf8.c_str(), -1, nullptr, 0);
    if (wideLength <= 0) {
        return;
    }
    std::wstring dbPathWide(static_cast<size_t>(wideLength), L'\0');
    const int converted = MultiByteToWideChar(CP_UTF8, 0, dbPathUtf8.c_str(), -1, dbPathWide.data(), wideLength);
    if (converted <= 0) {
        return;
    }
    dbPathWide.resize(static_cast<size_t>(converted - 1));
    DeleteFileW(dbPathWide.c_str());
    DeleteFileW((dbPathWide + L"-wal").c_str());
    DeleteFileW((dbPathWide + L"-shm").c_str());
}

// Task 4.10: drop the privileged connection after 10 minutes without
// significant recent activity (UI requests or filesystem-change volume).
constexpr std::chrono::milliseconds kIdleTimeout{10 * 60 * 1000};

const wchar_t* ConnectionStateName(ffengine::ConnectionState state) {
    switch (state) {
        case ffengine::ConnectionState::Disconnected: return L"disconnected";
        case ffengine::ConnectionState::Connecting: return L"connecting";
        case ffengine::ConnectionState::Handshaking: return L"handshaking";
        case ffengine::ConnectionState::Active: return L"active";
    }
    return L"unknown";
}

const wchar_t* UnavailableReasonName(ffengine::UnavailableReason reason) {
    switch (reason) {
        case ffengine::UnavailableReason::None: return L"none";
        case ffengine::UnavailableReason::ServiceNotRunning: return L"service-not-running";
        case ffengine::UnavailableReason::UnverifiedServiceIdentity: return L"unverified-service-identity";
        case ffengine::UnavailableReason::HandshakeRejected: return L"handshake-rejected";
        case ffengine::UnavailableReason::IncompatibleProtocolVersion: return L"incompatible-protocol-version";
        case ffengine::UnavailableReason::IdleDropped: return L"idle-dropped";
    }
    return L"unknown";
}

HANDLE gShutdownEvent = nullptr;
HANDLE gTeardownDoneEvent = nullptr;
constexpr wchar_t kShutdownWindowClassName[] = L"FastFilesEngineShutdownWindow";
constexpr std::chrono::milliseconds kUiOwnedZeroClientGrace{2000};

constexpr DWORD kAccessDeniedParentPollMs = 500;
constexpr std::chrono::seconds kTeardownWatchdogTimeout{10};

bool IsParentProcessAlive(DWORD pid, HANDLE queryHandle) noexcept {
    if (queryHandle != nullptr) {
        DWORD exitCode = 0;
        if (!GetExitCodeProcess(queryHandle, &exitCode)) {
            return false;
        }
        return exitCode == STILL_ACTIVE;
    }
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return true;
    }
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    bool found = false;
    if (Process32FirstW(snapshot, &entry)) {
        do {
            if (entry.th32ProcessID == pid) {
                found = true;
                break;
            }
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return found;
}

BOOL WINAPI ConsoleCtrlHandler(DWORD ctrlType) noexcept {
    switch (ctrlType) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
        case CTRL_CLOSE_EVENT:
        case CTRL_LOGOFF_EVENT:
        case CTRL_SHUTDOWN_EVENT:
            if (gShutdownEvent != nullptr) {
                SetEvent(gShutdownEvent);
            }
            if ((ctrlType == CTRL_CLOSE_EVENT || ctrlType == CTRL_LOGOFF_EVENT ||
                 ctrlType == CTRL_SHUTDOWN_EVENT) &&
                gTeardownDoneEvent != nullptr) {
                WaitForSingleObject(gTeardownDoneEvent, 4500);
            }
            return TRUE;
        default:
            return FALSE;
    }
}

LRESULT CALLBACK ShutdownWindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_QUERYENDSESSION:
            return TRUE;
        case WM_ENDSESSION:
            if (wParam != FALSE && gShutdownEvent != nullptr) {
                SetEvent(gShutdownEvent);
            }
            return 0;
        case WM_CLOSE:
            if (gShutdownEvent != nullptr) {
                SetEvent(gShutdownEvent);
            }
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

struct EngineCliOptions {
    std::optional<DWORD> uiOwnedParentPid;
    std::wstring dataDirOverride;
    std::wstring uiPipeOverride;
    std::wstring snapshotPrefixOverride;
};

EngineCliOptions ParseCliOptions(int argc, wchar_t** argv) {
    EngineCliOptions options;
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::wcscmp(argv[i], L"--ui-owned") == 0) {
            const wchar_t* raw = argv[i + 1];
            if (raw != nullptr && raw[0] != L'\0') {
                wchar_t* end = nullptr;
                const unsigned long parsed = std::wcstoul(raw, &end, 10);
                if (end != raw && *end == L'\0' && parsed > 0 && parsed <= 0xFFFFFFFFUL) {
                    options.uiOwnedParentPid = static_cast<DWORD>(parsed);
                }
            }
            ++i;
        } else if (std::wcscmp(argv[i], L"--data-dir") == 0) {
            if (argv[i + 1] != nullptr) {
                options.dataDirOverride = argv[i + 1];
            }
            ++i;
        } else if (std::wcscmp(argv[i], L"--ui-pipe") == 0) {
            if (argv[i + 1] != nullptr) {
                options.uiPipeOverride = argv[i + 1];
            }
            ++i;
        } else if (std::wcscmp(argv[i], L"--snapshot-prefix") == 0) {
            if (argv[i + 1] != nullptr) {
                options.snapshotPrefixOverride = argv[i + 1];
            }
            ++i;
        }
    }
    return options;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    // FF-P1-04: harden DLL search order before any Win32/COM/Shell library load.
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32 | LOAD_LIBRARY_SEARCH_APPLICATION_DIR);

    const EngineCliOptions cli = ParseCliOptions(argc, argv);
    const std::optional<DWORD> uiOwnedParentPid = cli.uiOwnedParentPid;

#if !defined(_DEBUG) && !defined(FASTFILES_RELEASE_TEST_BUILD)
    if (!ffsetup::ArePinnedSignaturesConfigured()) {
        ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::VolumeStateTransition,
                                      ffprotocol::DiagnosticCode::FFDIAG_AUTHENTICODE_PINS_UNCONFIGURED,
                                      {}, {}, L"authenticode-pins-unconfigured", ERROR_INVALID_DATA, 0});
        std::fwprintf(stderr,
                      L"FastFilesEngine: refusing non-debug startup because Authenticode pins are not provisioned.\n");
        return 1;
    }
#endif

    const std::wstring ownPath = GetOwnPath();
    const std::wstring installDir = DirectoryOf(ownPath);

    DWORD sessionId = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &sessionId);

    // FF-P0-05 / FF-P3-03: construct and wire all UiServer callbacks BEFORE
    // calling uiServer.Start(sessionId) so accepted UI client threads never race
    // with std::function writes. Declare idleManager AFTER volumeSessions so
    // reverse-order teardown stops idleManager before privilegedConnection and
    // indexPipeline.
    ffengine::IndexPipeline indexPipeline;
    ffengine::PrivilegedConnection privilegedConnection;
    ffengine::VolumeSessionManager volumeSessions(indexPipeline, privilegedConnection);
    ffengine::BackgroundVolumeCrawler backgroundCrawler(indexPipeline);
    ffengine::IdleManager idleManager;
    ffengine::UiServer uiServer;

    // The engine owns applying indexing decisions. Reload is notify-then-pull:
    // settings.json is atomically written by the UI before this message.
    uiServer.onReloadIndexingConfig = [&volumeSessions, &backgroundCrawler] {
        const auto indexing = ffprotocol::LoadSettings(false).indexing;
        volumeSessions.ReloadConfiguration(indexing);
        backgroundCrawler.ReloadSettings(indexing);
    };
    uiServer.onRequestUnavailableVolumes = [&indexPipeline] {
        std::vector<ffprotocol::UnavailableVolumeRecord> records;
        for (const auto& metadata : indexPipeline.GetAllVolumes()) {
            if (metadata.available) {
                continue;
            }
            ffprotocol::UnavailableVolumeRecord record{};
            record.volumeRowId = metadata.rowId;
            std::memcpy(record.volumeGuid, metadata.key.volumeGuid.data(), metadata.key.volumeGuid.size());
            record.serialNumber = metadata.key.serialNumber;
            record.entryCount = metadata.entryCount;
            records.push_back(record);
        }
        return records;
    };
    uiServer.onForgetUnavailableVolume = [&indexPipeline](int64_t volumeRowId) {
        const auto metadata = indexPipeline.GetVolumeMetadata(volumeRowId);
        if (!metadata) {
            return ffprotocol::ForgetUnavailableVolumeStatus::NotFound;
        }
        if (metadata->available) {
            return ffprotocol::ForgetUnavailableVolumeStatus::VolumeAvailable;
        }
        return indexPipeline.ForgetVolume(volumeRowId)
            ? ffprotocol::ForgetUnavailableVolumeStatus::Removed
            : ffprotocol::ForgetUnavailableVolumeStatus::Failed;
    };
    uiServer.onRequestFolderAggregate = [&indexPipeline](ffindexstore::VolumeRowId volumeId, ffindexstore::FileId parentFrn) -> std::optional<ffindexstore::Projection::FolderAggregate> {
        return indexPipeline.GetFolderAggregate(volumeId, parentFrn);
    };
    uiServer.onRequestStorageSnapshot = [&indexPipeline](const std::wstring& scopePath) {
        return indexPipeline.ExportStorageSnapshot(scopePath);
    };
    uiServer.onRequestIndexedSearch = [&indexPipeline](const ffprotocol::IndexedSearchRequest& request,
                                                       const ffengine::UiServer::SearchCancellation& cancelled) {
        return indexPipeline.SearchIndexed(request, nullptr, cancelled);
    };
    uiServer.onRequestVolumeStatus = [&volumeSessions] {
        return volumeSessions.CollectVolumeStatus();
    };
    uiServer.onSetIndexingPaused = [&volumeSessions, &backgroundCrawler](uint8_t scope, bool paused) {
        volumeSessions.SetIndexingPaused(scope, paused);
        backgroundCrawler.SetIndexingPaused(scope, paused);
    };
    uiServer.onActivity = [&idleManager, &indexPipeline] {
        idleManager.NotifyActivity();
        indexPipeline.NotifyUserActivity();
    };

    std::atomic<bool> uiEverConnected{false};
    HANDLE uiWakeEvent = uiOwnedParentPid.has_value() ? CreateEventW(nullptr, FALSE, FALSE, nullptr) : nullptr;
    uiServer.onClientCountChanged = [&idleManager, &uiEverConnected, uiWakeEvent](size_t activeClients) {
        idleManager.NotifyActiveClients(activeClients);
        if (activeClients > 0) {
            uiEverConnected.store(true, std::memory_order_release);
        }
        if (uiWakeEvent != nullptr) {
            SetEvent(uiWakeEvent);
        }
    };

    ffengine::UiServer::StartOptions uiServerOptions;
    uiServerOptions.pipeNameOverride = cli.uiPipeOverride;
    uiServerOptions.snapshotPrefixOverride = cli.snapshotPrefixOverride;
    if (!uiServer.Start(sessionId, uiServerOptions)) {
        if (uiWakeEvent != nullptr) {
            CloseHandle(uiWakeEvent);
        }
        ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::VolumeStateTransition,
                                      ffprotocol::DiagnosticCode::FFDIAG_ENGINE_UI_SERVER_START_FAILED,
                                      ownPath, {}, L"engine-ui-server-start-failed", GetLastError(), 0});
        return 1;
    }

    // Task 4.1: idempotently (re-)ensure the per-user Scheduled Task
    // registration is current on a tracked thread (never detached) when running
    // in scheduled/installed mode; skipped in --ui-owned, isolated test flags,
    // and release-test builds.
    std::jthread scheduledTaskThread;
#if !defined(FASTFILES_RELEASE_TEST_BUILD)
    const bool isolatedRun = !cli.dataDirOverride.empty() || !cli.uiPipeOverride.empty() ||
        !cli.snapshotPrefixOverride.empty();
    if (!uiOwnedParentPid.has_value() && !isolatedRun) {
        scheduledTaskThread = std::jthread([ownPath] {
            ffsetup::RegisterEngineScheduledTask(ownPath);
        });
    }
#endif

    bool indexDatabaseOpened = false;
    const std::string dbPathUtf8 = GetIndexDatabasePathUtf8(cli.dataDirOverride);
    if (!dbPathUtf8.empty()) {
        // index-durability-false-success-closure D6 (PA-006): the
        // delete-and-rebuild fallback is reserved for a *proven* corrupt
        // verdict. A failed open whose integrity check could not reach a
        // verdict -- an exclusive lock held by a lingering process, an
        // I/O hiccup, BUSY/LOCKED/NOMEM/IOERR -- is retried a bounded
        // number of times with the file preserved; destroying a healthy
        // index because a check was inconclusive is the failure this
        // closes. Corruption remains fatal exactly as before (task 1.7).
        constexpr int kOpenAttempts = 3;
        constexpr DWORD kOpenRetryDelayMs = 500;
        bool opened = false;
        for (int attempt = 0; attempt < kOpenAttempts && !opened; ++attempt) {
            if (attempt > 0) {
                Sleep(kOpenRetryDelayMs);
            }
            bool integrityFailed = false;
            opened = indexPipeline.Open(dbPathUtf8, &integrityFailed);
            if (!opened && integrityFailed) {
                ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::DatabaseError,
                                              ffprotocol::DiagnosticCode::FFDIAG_CORRUPT_DB,
                                              {}, {}, L"index-database-corrupt", ERROR_INVALID_DATA, 0});
                // Task 1.7's defined fallback: an existing database that fails
                // its integrity check is never trusted -- delete it (plus its
                // WAL/SHM siblings) and reopen a fresh, empty store, which the
                // normal scan/reconciliation machinery then rebuilds from a
                // fresh scan.
                std::fwprintf(stderr,
                              L"FastFilesEngine: index database at %hs failed its integrity check -- deleting it and rebuilding from a fresh scan\n",
                              dbPathUtf8.c_str());
                indexPipeline.Close();
                DeleteIndexDatabaseFiles(dbPathUtf8);
                opened = indexPipeline.Open(dbPathUtf8);
                break; // the fresh-reopen result is terminal: never delete again
            }
            if (!opened && attempt + 1 < kOpenAttempts) {
                ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::DatabaseError,
                                              ffprotocol::DiagnosticCode::FFDIAG_DB_INTEGRITY_INCONCLUSIVE,
                                              {}, {}, L"index-database-open-inconclusive-retry", ERROR_RETRY, 0});
            }
        }
        indexDatabaseOpened = opened;
        if (!opened) {
            ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::DatabaseError,
                                          ffprotocol::DiagnosticCode::FFDIAG_DATABASE_OPEN_FAILED,
                                          {}, {}, L"index-database-open-failed", ERROR_OPEN_FAILED, 0});
            // An unopenable durable store (for reasons other than
            // integrity, or if the delete-and-reopen fallback itself
            // failed) is not fatal to the process -- the engine still
            // serves degraded-mode browsing; scanning simply has nowhere
            // durable to persist to until the next restart finds a
            // healthy database (e.g. after the file is manually removed).
            std::fwprintf(stderr, L"FastFilesEngine: failed to open index database at %hs -- indexing disabled this session\n",
                          dbPathUtf8.c_str());
        }
    }

    const auto initialSettings = ffprotocol::LoadSettings(false);
    volumeSessions.ReloadConfiguration(initialSettings.indexing);
    backgroundCrawler.ReloadSettings(initialSettings.indexing);

    volumeSessions.SetSnapshotReadyCallback([&uiServer](ffindexstore::VolumeRowId,
                                                          ffprotocol::PooledSnapshotMap directories) {
        uiServer.MergeIndexDirectories(std::move(directories));
    });
    volumeSessions.SetVolumeUnavailableCallback(
        [&uiServer](ffindexstore::VolumeRowId, wchar_t driveLetter) { uiServer.RemoveVolumeDirectories(driveLetter); });
    volumeSessions.Start();

    backgroundCrawler.SetProgressPublishCallback([&uiServer](ffindexstore::VolumeRowId,
                                                              ffprotocol::PooledSnapshotMap directories) {
        uiServer.MergeIndexDirectories(std::move(directories));
    });

    // task 3.1/3.2: rebuild every already-known volume from the durable
    // store before the privileged connection even comes up, so a UI
    // window opened immediately at launch still sees whatever was
    // already persisted from a prior session, per volume, as soon as
    // that volume's rebuild completes.
    indexPipeline.RebuildAll([&uiServer, &indexPipeline](ffindexstore::VolumeRowId volumeId) {
        auto meta = indexPipeline.GetVolumeMetadata(volumeId);
        if (!meta || !meta->available) {
            return;
        }
        if (!meta->scanComplete) {
            // close-independent-validation-gaps 4.6: an interrupted initial
            // scan is rebuilt into the projection for durable correctness,
            // but its complete snapshot export is deferred. Exporting a
            // large incomplete volume synchronously here would block the
            // privileged connection from starting and delay cursor resume;
            // VolumeSessionManager forces the current view at ScanComplete.
            return;
        }
        const wchar_t driveLetter = ffengine::ResolveDriveLetterForVolumeKey(meta->key);
        if (driveLetter == L'\0') {
            return; // not currently mounted -- nothing to publish under yet
        }
        std::wstring prefix;
        prefix.push_back(driveLetter);
        prefix.push_back(L':');
        // memory-bounded-indexed-scale 5.1: bounded top-of-tree working-set
        // export at startup rebuild (see VolumeSessionManager scan-complete
        // publication for the same contract).
        uiServer.MergeIndexDirectories(indexPipeline.ExportDirectorySnapshotBoundedPooled(
            volumeId, prefix, ffengine::IndexPipeline::kInitialIndexedExportDirectories));
    });

    privilegedConnection.Start(installDir, [&uiServer, &volumeSessions, &backgroundCrawler](
                                               ffengine::ConnectionState state,
                                               ffengine::UnavailableReason reason) {
        // Keep the privileged-path failure stage visible in the metadata-only
        // diagnostic log. The UI intentionally exposes only degraded mode;
        // support and verification need to distinguish service absence from
        // mutual-authentication failure without logging peer contents.
        if (state == ffengine::ConnectionState::Disconnected && reason != ffengine::UnavailableReason::None) {
            const std::wstring detail = std::wstring(L"privileged-connection-")
                + ConnectionStateName(state) + L"/" + UnavailableReasonName(reason);
            ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::VolumeStateTransition,
                                          ffprotocol::DiagnosticCode::FFDIAG_ENGINE_CONNECT_FAILED,
                                          {}, {}, detail, ERROR_INVALID_DATA, 0});
        }
        const bool privilegedActive = state == ffengine::ConnectionState::Active;
        uiServer.SetEngineStatus(privilegedActive);
        backgroundCrawler.PauseForPrivilegedService(privilegedActive);
        volumeSessions.OnConnectionStateChanged(state);
    });

    if (indexDatabaseOpened) {
        backgroundCrawler.Start();
    }

    idleManager.Start(
        kIdleTimeout,
        [&indexPipeline] {
            const auto settings = ffprotocol::LoadSettings(false);
            // address-engineering-audit-findings 5.2: the idle callback is
            // the only production path allowed to attempt expensive VACUUM.
            indexPipeline.RunStoreMaintenance(true, settings.vacuumIntervalHours,
                                               settings.vacuumSizeGrowthPercent);
        },
        [&privilegedConnection] { privilegedConnection.DropForIdle(); },
        [&privilegedConnection] { privilegedConnection.RequestReconnect(); });

    // Structured shutdown: console control handler + lightweight hidden
    // message-only window (WM_QUERYENDSESSION/WM_ENDSESSION/WM_CLOSE) +
    // multi-window safe --ui-owned <parentPid> lifecycle tracking.
    gShutdownEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    gTeardownDoneEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (gShutdownEvent == nullptr || gTeardownDoneEvent == nullptr) {
        ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::VolumeStateTransition,
                                      ffprotocol::DiagnosticCode::FFDIAG_ENGINE_PARK_EVENT_FAILED,
                                      ownPath, {}, L"engine-park-event-failed", GetLastError(), 0});
        if (scheduledTaskThread.joinable()) scheduledTaskThread.join();
        idleManager.Stop();
        backgroundCrawler.Stop();
        uiServer.Stop();
        volumeSessions.Stop();
        privilegedConnection.Stop();
        indexPipeline.Close();
        if (uiWakeEvent != nullptr) CloseHandle(uiWakeEvent);
        if (gShutdownEvent != nullptr) { CloseHandle(gShutdownEvent); gShutdownEvent = nullptr; }
        if (gTeardownDoneEvent != nullptr) { CloseHandle(gTeardownDoneEvent); gTeardownDoneEvent = nullptr; }
        return 1;
    }

    const BOOL ctrlHandlerRegistered = SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);

    const HINSTANCE hInstance = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = ShutdownWindowProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = kShutdownWindowClassName;
    const ATOM shutdownClassAtom = RegisterClassExW(&wc);
    HWND shutdownWindow = nullptr;
    if (shutdownClassAtom != 0) {
        shutdownWindow = CreateWindowExW(
            0, kShutdownWindowClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, hInstance, nullptr);
    }

    HANDLE parentProcess = nullptr;
    HANDLE parentQueryProcess = nullptr;
    bool parentExited = false;
    bool useParentLivenessPoll = false;
    if (uiOwnedParentPid.has_value()) {
        parentProcess = OpenProcess(SYNCHRONIZE, FALSE, *uiOwnedParentPid);
        if (parentProcess == nullptr) {
            if (GetLastError() == ERROR_ACCESS_DENIED) {
                parentQueryProcess = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, *uiOwnedParentPid);
                if (!IsParentProcessAlive(*uiOwnedParentPid, parentQueryProcess)) {
                    parentExited = true;
                } else {
                    useParentLivenessPoll = true;
                }
            } else {
                parentExited = true;
            }
        }
    }

    std::optional<std::chrono::steady_clock::time_point> zeroClientsSince;
    while (WaitForSingleObject(gShutdownEvent, 0) != WAIT_OBJECT_0) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                SetEvent(gShutdownEvent);
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (WaitForSingleObject(gShutdownEvent, 0) == WAIT_OBJECT_0) {
            break;
        }

        DWORD waitMs = INFINITE;
        if (uiOwnedParentPid.has_value()) {
            const size_t activeClients = uiServer.ActiveClientCount();
            if (activeClients > 0) {
                uiEverConnected.store(true, std::memory_order_release);
            }
            const bool everConnected = uiEverConnected.load(std::memory_order_acquire);
            if (!everConnected) {
                if (useParentLivenessPoll && !parentExited &&
                    !IsParentProcessAlive(*uiOwnedParentPid, parentQueryProcess)) {
                    parentExited = true;
                }
                if (parentExited) {
                    break;
                }
                if (useParentLivenessPoll) {
                    waitMs = (std::min)(waitMs, kAccessDeniedParentPollMs);
                }
            } else if (activeClients == 0) {
                const auto now = std::chrono::steady_clock::now();
                if (!zeroClientsSince.has_value()) {
                    zeroClientsSince = now;
                }
                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    now - *zeroClientsSince);
                if (elapsed >= kUiOwnedZeroClientGrace) {
                    break;
                }
                waitMs = static_cast<DWORD>((kUiOwnedZeroClientGrace - elapsed).count());
            } else {
                zeroClientsSince.reset();
            }
        }

        HANDLE waitHandles[3]{};
        DWORD waitCount = 0;
        waitHandles[waitCount++] = gShutdownEvent;
        if (uiWakeEvent != nullptr) {
            waitHandles[waitCount++] = uiWakeEvent;
        }
        DWORD parentHandleIndex = WAIT_FAILED;
        if (parentProcess != nullptr) {
            parentHandleIndex = waitCount;
            waitHandles[waitCount++] = parentProcess;
        }

        const DWORD waitResult = MsgWaitForMultipleObjects(waitCount, waitHandles, FALSE, waitMs, QS_ALLINPUT);
        if (parentHandleIndex != WAIT_FAILED && waitResult == WAIT_OBJECT_0 + parentHandleIndex) {
            parentExited = true;
            CloseHandle(parentProcess);
            parentProcess = nullptr;
        }
    }

    if (parentProcess != nullptr) {
        CloseHandle(parentProcess);
        parentProcess = nullptr;
    }
    if (parentQueryProcess != nullptr) {
        CloseHandle(parentQueryProcess);
        parentQueryProcess = nullptr;
    }

    // Signal background maintenance to interrupt immediately and guard the
    // teardown sequence with a bounded watchdog so a wedged worker cannot
    // leave SQLite WAL locks held indefinitely.
    indexPipeline.BeginShutdown();
    std::mutex teardownWatchdogMutex;
    std::condition_variable teardownWatchdogCv;
    bool teardownCompleted = false;
    std::atomic<bool> inPipelineClose{false};
    std::thread teardownWatchdog([&] {
        std::unique_lock<std::mutex> lock(teardownWatchdogMutex);
        const bool finished = teardownWatchdogCv.wait_for(
            lock, kTeardownWatchdogTimeout, [&] { return teardownCompleted; });
        if (finished) {
            return;
        }
        ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::VolumeStateTransition,
                                      ffprotocol::DiagnosticCode::FFDIAG_ENGINE_PARK_EVENT_FAILED,
                                      ownPath, {}, L"engine-teardown-watchdog-timeout", ERROR_TIMEOUT, 0});
        if (!inPipelineClose.load(std::memory_order_acquire)) {
            indexPipeline.TryEmergencyClose();
        }
        TerminateProcess(GetCurrentProcess(), 1);
    });

    // Deterministic teardown order:
    // 1) Task Scheduler helper -> 2) idleManager -> 3) backgroundCrawler ->
    // 4) uiServer -> 5) volumeSessions -> 6) privilegedConnection -> 7) indexPipeline
    if (scheduledTaskThread.joinable()) {
        scheduledTaskThread.join();
    }
    idleManager.Stop();
    backgroundCrawler.Stop();
    uiServer.Stop();
    volumeSessions.Stop();
    privilegedConnection.Stop();
    inPipelineClose.store(true, std::memory_order_release);
    indexPipeline.Close();
    {
        std::lock_guard<std::mutex> lock(teardownWatchdogMutex);
        teardownCompleted = true;
    }
    teardownWatchdogCv.notify_all();
    if (teardownWatchdog.joinable()) {
        teardownWatchdog.join();
    }

    if (uiWakeEvent != nullptr) {
        CloseHandle(uiWakeEvent);
        uiWakeEvent = nullptr;
    }
    if (shutdownWindow != nullptr) {
        DestroyWindow(shutdownWindow);
        shutdownWindow = nullptr;
    }
    if (shutdownClassAtom != 0) {
        UnregisterClassW(kShutdownWindowClassName, hInstance);
    }
    if (ctrlHandlerRegistered) {
        SetConsoleCtrlHandler(ConsoleCtrlHandler, FALSE);
    }
    if (gTeardownDoneEvent != nullptr) {
        SetEvent(gTeardownDoneEvent);
        CloseHandle(gTeardownDoneEvent);
        gTeardownDoneEvent = nullptr;
    }
    if (gShutdownEvent != nullptr) {
        CloseHandle(gShutdownEvent);
        gShutdownEvent = nullptr;
    }
    return 0;
}
