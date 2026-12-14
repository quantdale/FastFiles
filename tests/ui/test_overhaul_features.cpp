#include "ArchiveOperations.h"
#include "BatchRenameDialog.h"
#include "CommandSystem.h"
#include "DriveInfo.h"
#include "ffprotocol/Settings.h"
#include "ffui/TreemapLayout.h"
#include "../TestSupport.h"

#include <cmath>
#include <memory>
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
        Check(found->UsedRatio() >= 0.0 && found->UsedRatio() <= 1.0, "UsedRatio is bounded in [0, 1]");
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
    TestBatchRenamePlanner();
    TestShortcutRoundTrip();
    TestArchiveDetection();
    TestDriveMetadataQuery();
    TestSquarifiedTreemapAspectRatios();
    TestSettingsV2Fields();
    return FailureCount() == 0 ? 0 : 1;
}
