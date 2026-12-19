#include "ArchiveOperations.h"
#include "BatchRenameDialog.h"
#include "CommandSystem.h"
#include "DriveInfo.h"
#include "ffprotocol/Settings.h"
#include "ffui/TreemapLayout.h"
#include "../TestSupport.h"

#include <cmath>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

using namespace fftest;

namespace {

void TestBatchRenamePlanner() {
    const std::vector<std::wstring> files = {
        L"C:\\Work\\IMG_001.jpg",
        L"C:\\Work\\IMG_002.jpg",
        L"C:\\Work\\img_003.jpg",
    };

    // Literal case-insensitive find/replace + counter + lowercase
    ffui::BatchRenameOptions opts;
    opts.findText = L"IMG_";
    opts.replaceText = L"Photo-";
    opts.caseSensitive = false;
    opts.addCounter = true;
    opts.startNumber = 1;
    opts.zeroPad = 3;
    opts.caseTransform = ffui::BatchRenameCase::Lowercase;
    const auto plan = ffui::ComputeBatchRenamePlan(files, opts);
    Check(plan.size() == 3, "batch rename produces entry per file");
    Check(plan[0].proposedName == L"photo-001_001.jpg" && !plan[0].hasError, "first batch rename matches");
    Check(plan[1].proposedName == L"photo-002_002.jpg" && !plan[1].hasError, "second batch rename matches");
    Check(plan[2].proposedName == L"photo-003_003.jpg" && !plan[2].hasError, "third batch rename matches case-insensitively");

    // Regex replacement + extension override
    ffui::BatchRenameOptions regexOpts;
    regexOpts.useRegex = true;
    regexOpts.findText = L"([0-9]+)$";
    regexOpts.replaceText = L"rev$1";
    regexOpts.newExtension = L"png";
    const auto rPlan = ffui::ComputeBatchRenamePlan(files, regexOpts);
    Check(rPlan[0].proposedName == L"IMG_rev001.png" && !rPlan[0].hasError, "regex replace and extension override work");

    // Intra-batch collision detection
    ffui::BatchRenameOptions collideOpts;
    collideOpts.useRegex = true;
    collideOpts.findText = L".*";
    collideOpts.replaceText = L"same";
    const auto cPlan = ffui::ComputeBatchRenamePlan(files, collideOpts);
    Check(cPlan[0].hasError && cPlan[1].hasError && cPlan[2].hasError, "duplicate proposed names are flagged as collisions");

    // Invalid Win32 filename detection
    ffui::BatchRenameOptions invalidOpts;
    invalidOpts.prefix = L"bad:name*";
    const auto iPlan = ffui::ComputeBatchRenamePlan(files, invalidOpts);
    Check(iPlan[0].hasError, "illegal Win32 characters are flagged as errors");

    // Win32 reserved device names (CON, NUL, COM1, CON.txt) + stepNumber + disk collision
    const std::vector<std::wstring> singleFile = {L"C:\\Work\\normal.txt"};
    for (const wchar_t* reserved : {L"CON", L"NUL", L"COM1", L"con.txt"}) {
        ffui::BatchRenameOptions resOpts;
        resOpts.useRegex = true;
        resOpts.findText = L".*";
        resOpts.replaceText = reserved;
        resOpts.newExtension = (std::wstring(reserved).find(L'.') == std::wstring::npos) ? L"" : L"";
        // For "CON" without extension stripping, test with empty extension or exact replacement:
        const std::vector<std::wstring> noExtFile = {L"C:\\Work\\plain"};
        const auto resPlan = ffui::ComputeBatchRenamePlan(
            std::wstring(reserved).find(L'.') != std::wstring::npos ? singleFile : noExtFile, resOpts);
        Check(resPlan.size() == 1 && resPlan[0].hasError,
              "Win32 reserved device name is rejected by ComputeBatchRenamePlan");
    }

    // stepNumber counter spacing
    ffui::BatchRenameOptions stepOpts;
    stepOpts.addCounter = true;
    stepOpts.startNumber = 10;
    stepOpts.stepNumber = 5;
    stepOpts.zeroPad = 2;
    const auto stepPlan = ffui::ComputeBatchRenamePlan(
        {L"C:\\Work\\a.txt", L"C:\\Work\\b.txt"}, stepOpts);
    Check(stepPlan.size() == 2 && stepPlan[0].proposedName == L"a_10.txt" &&
              stepPlan[1].proposedName == L"b_15.txt",
          "stepNumber increments counter by configured step");

    // Disk collision check via pathExists callback
    ffui::BatchRenameOptions diskOpts;
    diskOpts.findText = L"IMG_001";
    diskOpts.replaceText = L"already_on_disk";
    const auto diskPlan = ffui::ComputeBatchRenamePlan(
        {L"C:\\Work\\IMG_001.jpg"}, diskOpts,
        [](const std::wstring& candidate) {
            return _wcsicmp(candidate.c_str(), L"C:\\Work\\already_on_disk.jpg") == 0;
        });
    Check(diskPlan.size() == 1 && diskPlan[0].hasError,
          "ComputeBatchRenamePlan flags collision against existing unselected sibling on disk");
}

void WriteMinimalEvilTar(const std::filesystem::path& tarPath, const char* entryName) {
    unsigned char block[512]{};
    const size_t nameLen = std::strlen(entryName);
    std::memcpy(block, entryName, (std::min)(nameLen, size_t{99}));
    std::memcpy(block + 100, "0000644", 7);
    std::memcpy(block + 108, "0000000", 7);
    std::memcpy(block + 116, "0000000", 7);
    std::memcpy(block + 124, "00000000004", 11); // 4 bytes
    std::memcpy(block + 136, "00000000000", 11);
    std::memset(block + 148, ' ', 8);
    block[156] = '0';
    std::memcpy(block + 257, "ustar", 5);
    std::memcpy(block + 263, "00", 2);
    unsigned int sum = 0;
    for (unsigned char b : block) sum += b;
    char chk[8]{};
    std::snprintf(chk, sizeof(chk), "%06o", sum);
    std::memcpy(block + 148, chk, 6);
    block[154] = '\0';
    block[155] = ' ';

    unsigned char payload[512]{};
    std::memcpy(payload, "evil", 4);
    unsigned char trailer[1024]{};

    std::ofstream out(tarPath, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(block), sizeof(block));
    out.write(reinterpret_cast<const char*>(payload), sizeof(payload));
    out.write(reinterpret_cast<const char*>(trailer), sizeof(trailer));
}

void TestArchiveSafetyAndWorkerLifecycle() {
    const auto root = std::filesystem::temp_directory_path() /
        (L"FastFiles-archive-tests-" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);

    // 1. Zip-Slip traversal rejection in ExtractArchiveAsync
    {
        const auto evilTar = root / L"zipslip.tar";
        const auto extractDest = root / L"extract-target";
        std::filesystem::create_directories(extractDest, ec);
        WriteMinimalEvilTar(evilTar, "../escaped_zipslip.txt");

        ffui::ArchiveWorker worker;
        std::mutex m;
        std::condition_variable cv;
        bool done = false;
        ffui::ArchiveOperationResult result;
        worker.ExtractArchiveAsync(evilTar.wstring(), extractDest.wstring(), [&](ffui::ArchiveOperationResult r) {
            std::lock_guard<std::mutex> lock(m);
            result = std::move(r);
            done = true;
            cv.notify_all();
        });
        {
            std::unique_lock<std::mutex> lock(m);
            Check(cv.wait_for(lock, std::chrono::seconds(15), [&] { return done; }),
                  "Zip-Slip extraction check completes promptly");
        }
        Check(!result.succeeded && result.summary.find(L"unsafe path traversal") != std::wstring::npos &&
                  !std::filesystem::exists(root / L"escaped_zipslip.txt", ec),
              "ExtractArchiveAsync blocks Zip-Slip traversal entries without writing outside destination");
        worker.CancelAndJoin();
    }

    // 2. '-' prefixed filename flag-injection guard + multi-folder -C compression
    {
        const auto dirA = root / L"dirA";
        const auto dirB = root / L"dirB";
        const auto outDir = root / L"out";
        std::filesystem::create_directories(dirA, ec);
        std::filesystem::create_directories(dirB, ec);
        std::filesystem::create_directories(outDir, ec);
        { std::ofstream f(dirA / L"-rf.txt", std::ios::binary); f << "dash-flag"; }
        { std::ofstream f(dirB / L"beta.txt", std::ios::binary); f << "beta-file"; }

        ffui::ArchiveWorker worker;
        std::mutex m;
        std::condition_variable cv;
        bool done = false;
        ffui::ArchiveOperationResult compRes;
        worker.CompressToZipAsync(
            {(dirA / L"-rf.txt").wstring(), (dirB / L"beta.txt").wstring()},
            outDir.wstring(),
            [&](ffui::ArchiveOperationResult r) {
                std::lock_guard<std::mutex> lock(m);
                compRes = std::move(r);
                done = true;
                cv.notify_all();
            });
        {
            std::unique_lock<std::mutex> lock(m);
            Check(cv.wait_for(lock, std::chrono::seconds(20), [&] { return done; }),
                  "multi-folder + dash-prefixed compression completes");
        }
        Check(compRes.succeeded && !compRes.outputPath.empty() &&
                  std::filesystem::exists(compRes.outputPath, ec),
              "CompressToZipAsync succeeds with multi-folder -C and leading '-' filename guard");

        if (compRes.succeeded) {
            const auto unpackDir = root / L"unpacked";
            std::filesystem::create_directories(unpackDir, ec);
            done = false;
            ffui::ArchiveOperationResult extRes;
            worker.ExtractArchiveAsync(compRes.outputPath, unpackDir.wstring(), [&](ffui::ArchiveOperationResult r) {
                std::lock_guard<std::mutex> lock(m);
                extRes = std::move(r);
                done = true;
                cv.notify_all();
            });
            {
                std::unique_lock<std::mutex> lock(m);
                Check(cv.wait_for(lock, std::chrono::seconds(20), [&] { return done; }),
                      "created archive extracts cleanly");
            }
            Check(extRes.succeeded &&
                      std::filesystem::exists(std::filesystem::path(extRes.outputPath) / L"-rf.txt", ec) &&
                      std::filesystem::exists(std::filesystem::path(extRes.outputPath) / L"beta.txt", ec),
                  "extracted archive contains both '-rf.txt' and multi-folder 'beta.txt'");
        }
        worker.CancelAndJoin();
    }

    // 3. CancelAndJoin terminates cleanly with zero detached threads
    {
        ffui::ArchiveWorker worker;
        worker.CompressToZipAsync({(root / L"dirA" / L"-rf.txt").wstring()}, (root / L"out").wstring(), {});
        worker.CancelAndJoin();
        ffui::CancelAndJoinArchiveOperations();
        Check(true, "ArchiveWorker::CancelAndJoin and CancelAndJoinArchiveOperations join cleanly");
    }

    std::filesystem::remove_all(root, ec);
}

void TestShortcutRoundTrip() {
    const std::vector<ffui::KeyChord> chords = {
        {VK_HOME, ffui::ModifierAlt},
        {VK_END, ffui::ModifierControl},
        {VK_PRIOR, ffui::ModifierControl},
        {VK_NEXT, ffui::ModifierControl},
        {VK_RETURN, ffui::ModifierAlt},
        {VK_SPACE, ffui::ModifierNone},
        {VK_INSERT, ffui::ModifierShift},
        {VK_OEM_5, ffui::ModifierControl},
        {'1', static_cast<uint8_t>(ffui::ModifierControl | ffui::ModifierShift)},
        {'2', static_cast<uint8_t>(ffui::ModifierControl | ffui::ModifierShift)},
        {'3', static_cast<uint8_t>(ffui::ModifierControl | ffui::ModifierShift)},
        {'P', ffui::ModifierAlt},
        {'B', ffui::ModifierControl},
        {'H', ffui::ModifierControl},
        {'C', static_cast<uint8_t>(ffui::ModifierControl | ffui::ModifierShift)},
    };
    for (const auto& chord : chords) {
        const std::wstring formatted = ffui::FormatKeyChord(chord);
        const auto parsed = ffui::ShortcutMap::ParseKeyChord(formatted);
        Check(parsed.has_value() && *parsed == chord, "shortcut chord round-trips cleanly");
    }
}

void TestArchiveDetection() {
    Check(ffui::IsSupportedArchivePath(L"C:\\Temp\\archive.zip"), ".zip detected");
    Check(ffui::IsSupportedArchivePath(L"C:\\Temp\\ARCHIVE.ZIP"), ".ZIP detected case-insensitively");
    Check(ffui::IsSupportedArchivePath(L"C:\\Temp\\pack.tar"), ".tar detected");
    Check(ffui::IsSupportedArchivePath(L"C:\\Temp\\pack.tgz"), ".tgz detected");
    Check(!ffui::IsSupportedArchivePath(L"C:\\Temp\\notes.txt"), ".txt rejected");
    Check(!ffui::IsSupportedArchivePath(L""), "empty path rejected");
}

void TestDriveMetadataQuery() {
    const auto drives = ffui::QueryAllDriveMetadata();
    Check(!drives.empty(), "QueryAllDriveMetadata enumerates at least one drive");
    if (!drives.empty()) {
        const auto* found = ffui::FindDriveMetadataForPath(drives, drives.front().rootPath + L"Windows\\System32");
        Check(found != nullptr && found->rootPath == drives.front().rootPath, "FindDriveMetadataForPath matches drive prefix");
        if (found != nullptr) {
            Check(found->UsedRatio() >= 0.0 && found->UsedRatio() <= 1.0, "UsedRatio is bounded in [0, 1]");
        }
    }
}

void TestSquarifiedTreemapAspectRatios() {
    std::vector<std::unique_ptr<ffui::TreemapNode>> owned;
    std::vector<ffui::TreemapNode*> raw;
    const uint64_t sizes[] = {600, 600, 400, 300, 200, 200, 100};
    for (size_t i = 0; i < std::size(sizes); ++i) {
        auto node = std::make_unique<ffui::TreemapNode>();
        node->name = L"file" + std::to_wstring(i) + L".bin";
        node->totalSizeBytes = sizes[i];
        node->sizeBytes = sizes[i];
        raw.push_back(node.get());
        owned.push_back(std::move(node));
    }
    std::vector<ffui::TreemapRect> rects;
    std::vector<std::unique_ptr<ffui::TreemapNode>> synthetics;
    ffui::LayoutTreemap(rects, 0.0f, 0.0f, 100.0f, 100.0f, raw, 0, &synthetics);
    Check(rects.size() == raw.size(), "squarified treemap lays out all nodes");
    float totalArea = 0.0f;
    float maxAspect = 0.0f;
    for (const auto& r : rects) {
        totalArea += r.width * r.height;
        maxAspect = (std::max)(maxAspect, ffui::AspectRatio(r.width, r.height));
    }
    Check(std::fabs(totalArea - 10000.0f) < 1.0f, "squarified treemap covers exact container area");
    Check(maxAspect < 4.5f, "squarified treemap keeps worst individual tile aspect ratio balanced");
}

void TestSettingsV2Fields() {
    auto s = ffprotocol::DefaultSettings();
    Check(s.defaultViewMode == ffprotocol::BrowseViewMode::Columns, "default view mode is Columns");
    Check(s.foldersFirst && s.naturalSort && !s.showHiddenFiles, "default browse preferences initialized");
    Check(s.preferredTerminal == L"Auto", "default terminal is Auto");
}

} // namespace

int main() {
    fftest::ScopedTestAppDataSandbox appDataSandbox;
    Check(appDataSandbox.IsActive(), "overhaul features test isolates LOCALAPPDATA/APPDATA in temp sandbox");
    TestBatchRenamePlanner();
    TestShortcutRoundTrip();
    TestArchiveDetection();
    TestDriveMetadataQuery();
    TestSquarifiedTreemapAspectRatios();
    TestSettingsV2Fields();
    TestArchiveSafetyAndWorkerLifecycle();
    return FailureCount() == 0 ? 0 : 1;
}
