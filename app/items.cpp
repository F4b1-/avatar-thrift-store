#include "items.h"

#include "profiles.h"
#include "storage.h"
#include "../core/account.h"
#include "../core/avatar_item.h"
#include "../core/stfs.h"
#include "../core/stfs_package.h"

#include "stb_image.h"
#include "xsdk/log.h"

#include <ctype.h>

#include <algorithm>
#include <set>

static const char* kItemsFolder = "game:\\AvatarItems";
static const size_t kMaxReportedErrors = 3;
// How often "Unlock all" logs its progress.
static const size_t kLogEveryFiles = 50;
// Enough of a package for its type, display name and asset id.
static const u32 kItemHeaderBytes = 0x1800;

const char* ItemsFolder()
{
    return kItemsFolder;
}

static std::string Join(const std::string& relative, const std::string& name)
{
    return relative.empty() ? name : relative + "\\" + name;
}

static std::string FullPath(const std::string& relative)
{
    return relative.empty() ? kItemsFolder : std::string(kItemsFolder) + "\\" + relative;
}

static std::string ContentFolder()
{
    return "Content\\0000000000000000\\" + AvatarItemContentSubfolder(kAvatarDefaultTitleId);
}

static std::string InstalledFolder(const Drive& drive)
{
    return drive.root + "\\" + ContentFolder() + "\\";
}

// The online XUIDs an installed item is licensed to (none if it isn't installed).
// Only the license entries are read.
static std::vector<u64> InstalledLicensees(const std::string& path)
{
    std::vector<u64> xuids;
    std::vector<u8> header;
    const u32 bytes = kStfsOffsetLicenses + kStfsLicenseCount * 16;
    if (!ReadFilePrefix(path, bytes, &header) || header.size() != bytes)
        return xuids;
    for (int i = 1; i < kStfsLicenseCount; i++)
    {
        u64 xuid = 0;
        for (int b = 0; b < 8; b++)
            xuid = xuid << 8 | header[kStfsOffsetLicenses + i * 16 + b];
        if (IsOnlineXuid(xuid))
            xuids.push_back(xuid);
    }
    return xuids;
}

static bool InstalledFor(const std::string& path, const std::vector<u64>& licensees)
{
    std::vector<u64> xuids = InstalledLicensees(path);
    if (xuids.empty())
        return false;
    for (size_t i = 0; i < licensees.size(); i++)
        if (std::find(xuids.begin(), xuids.end(), licensees[i]) == xuids.end())
            return false;
    return true;
}

static void AddUnique(std::vector<u64>* xuids, u64 xuid)
{
    if (IsOnlineXuid(xuid) && std::find(xuids->begin(), xuids->end(), xuid) == xuids->end())
        xuids->push_back(xuid);
}

std::vector<u64> ItemLicensees(const std::vector<ProfileEntry>& profiles)
{
    std::vector<u64> licensees(1, kSharedOnlineXuid);
    for (size_t i = 0; i < profiles.size(); i++)
        if (profiles[i].error.empty() && profiles[i].info.kind == kProfileLive)
            AddUnique(&licensees, profiles[i].info.onlineXuid);
    std::vector<u64> signedIn = SignedInOnlineXuids();
    for (size_t i = 0; i < signedIn.size(); i++)
        AddUnique(&licensees, signedIn[i]);
    return licensees;
}

// Entry [1] gets the shared XUID, the rest go into free entries.
static AvatarPatchOptions PatchOptions(const std::vector<u64>& licensees)
{
    AvatarPatchOptions options;
    options.newTitleId = kAvatarDefaultTitleId;
    options.setXuid = true;
    options.xuid = kSharedOnlineXuid;
    options.extraXuids = licensees;
    return options;
}

std::string FolderName(const std::string& relative)
{
    size_t slash = relative.rfind('\\');
    return slash == std::string::npos ? relative : relative.substr(slash + 1);
}

static std::string Lower(const std::string& text)
{
    std::string out(text);
    for (size_t i = 0; i < out.size(); i++)
        out[i] = (char)tolower((unsigned char)out[i]);
    return out;
}

static bool LessIgnoringCase(const std::string& a, const std::string& b)
{
    return Lower(a) < Lower(b);
}

static bool ItemLess(const Item& a, const Item& b)
{
    std::string la = Lower(a.name);
    std::string lb = Lower(b.name);
    if (la != lb)
        return la < lb;
    return a.body != b.body ? a.body < b.body : a.path < b.path;
}

static bool FolderPathLess(const std::string& a, const std::string& b)
{
    std::string na = Lower(FolderName(a));
    std::string nb = Lower(FolderName(b));
    return na != nb ? na < nb : Lower(a) < Lower(b);
}

// A PNG scaled to kIconSize (nearest pixel), as ARGB.
static bool DecodeIcon(const u8* png, u32 bytes, std::vector<u32>* icon)
{
    int w = 0;
    int h = 0;
    int channels = 0;
    unsigned char* rgba = stbi_load_from_memory(png, (int)bytes, &w, &h, &channels, 4);
    if (!rgba)
        return false;
    icon->resize(kIconSize * kIconSize);
    for (int y = 0; y < kIconSize; y++)
        for (int x = 0; x < kIconSize; x++)
        {
            const unsigned char* p = rgba + ((y * h / kIconSize) * w + (x * w / kIconSize)) * 4;
            (*icon)[y * kIconSize + x] = (u32)p[3] << 24 | (u32)p[0] << 16 | (u32)p[1] << 8 | p[2];
        }
    stbi_image_free(rgba);
    return true;
}

static std::string Upper(const std::string& text)
{
    std::string out(text);
    for (size_t i = 0; i < out.size(); i++)
        out[i] = (char)toupper((unsigned char)out[i]);
    return out;
}

// Reads the start of the file at `path` (below AvatarItems) into `header`; false
// unless it is a package of an avatar item. Other files in the folders (notes,
// pictures, other packages) are left out of the listing and of "Unlock all".
static bool ReadAvatarItemHeader(const std::string& path, std::vector<u8>* header, StfsHeader* h)
{
    std::string error;
    return ReadFilePrefix(FullPath(path), kItemHeaderBytes, header) && !header->empty() &&
           StfsParseHeader(&(*header)[0], (u32)header->size(), h, &error) && h->contentType == kContentTypeAvatarItem;
}

// The first stage, for listing: the header's start only (the display name ends
// at 0x1711), no hash check, no preview. `installed` comes from whether a file
// of the patched name is in a Content folder; LoadItemDetails checks it. False
// for a file that isn't an avatar item.
static bool ReadItemHeader(const std::string& relative, const std::string& fileName,
                           const std::set<std::string>& installedNames, Item* out)
{
    Item& item = *out;
    item.path = Join(relative, fileName);
    item.name = fileName;
    item.body = kAvatarBodyUnknown;
    item.installed = false;
    item.detailsLoaded = false;

    std::vector<u8> header;
    StfsHeader h;
    if (!ReadAvatarItemHeader(item.path, &header, &h))
        return false;
    // Avatar items' display names start with a slash ("/Ducktales Logo Tee").
    if (!h.displayName.empty())
        item.name = h.displayName[0] == '/' ? h.displayName.substr(1) : h.displayName;
    item.body = AvatarItemBodyType(&header[0]);
    item.installedName = AvatarItemPatchedFileName(&header[0], kAvatarDefaultTitleId);
    item.installed = installedNames.count(Upper(item.installedName)) != 0;
    return true;
}

void LoadItemDetails(Item* item, const std::vector<u64>& licensees, const std::vector<Drive>& drives)
{
    if (item->detailsLoaded)
        return;
    item->detailsLoaded = true;

    // Items are small (tens of KB), and the preview, icon.png, is inside the package.
    std::vector<u8> data;
    if (!ReadWholeFile(FullPath(item->path), &data) || data.empty())
    {
        item->error = "cannot read the file";
        return;
    }
    if (!AvatarItemValidate(&data[0], (u32)data.size(), &item->error))
        return;

    // icon.png is 128 x 128; the header's thumbnail is a 64 x 64 stand-in.
    StfsPackage pkg;
    std::vector<u8> png;
    const StfsFileEntry* icon = NULL;
    if (pkg.Open(&data[0], (u32)data.size(), NULL) && (icon = pkg.FindFile("icon.png")) != NULL &&
        pkg.ReadFile(*icon, &png, NULL) && !png.empty())
        DecodeIcon(&png[0], (u32)png.size(), &item->icon);
    const u8* thumbnail = NULL;
    u32 thumbnailBytes = 0;
    if (item->icon.empty() && StfsThumbnail(&data[0], (u32)data.size(), &thumbnail, &thumbnailBytes))
        DecodeIcon(thumbnail, thumbnailBytes, &item->icon);

    if (item->installed)
        for (size_t i = 0; i < drives.size(); i++)
            if (InstalledFor(InstalledFolder(drives[i]) + item->installedName, licensees))
                item->installedOn.push_back(drives[i].name);
    item->installed = !item->installedOn.empty();
}

ScanFolderJob::ScanFolderJob() : m_driveNext(0), m_listed(false), m_next(0), m_finished(true)
{
}

void ScanFolderJob::Start(const std::string& relative, const std::vector<Drive>& drives)
{
    *this = ScanFolderJob();
    m_relative = relative;
    m_drives = drives;
    m_finished = false;
}

void ScanFolderJob::Step()
{
    if (m_finished)
        return;
    // One listing of each Content folder instead of lookups per item.
    if (m_driveNext < m_drives.size())
    {
        std::vector<std::string> installed = ListFolder(InstalledFolder(m_drives[m_driveNext++]), false);
        for (size_t i = 0; i < installed.size(); i++)
            m_installedNames.insert(Upper(installed[i]));
        return;
    }
    if (!m_listed)
    {
        std::string full = FullPath(m_relative);
        m_files = ListFolder(full, false);
        m_listing.items.reserve(m_files.size());
        m_listing.folders = ListFolder(full, true);
        std::sort(m_listing.folders.begin(), m_listing.folders.end(), LessIgnoringCase);
        m_listed = true;
        if (m_files.empty())
            m_finished = true;
        return;
    }
    if (m_next < m_files.size())
    {
        Item item;
        if (ReadItemHeader(m_relative, m_files[m_next++], m_installedNames, &item))
            m_listing.items.push_back(item);
    }
    if (m_next >= m_files.size())
    {
        std::sort(m_listing.items.begin(), m_listing.items.end(), ItemLess);
        m_finished = true;
    }
}

void ScanFolderJob::TakeListing(ItemListing* out)
{
    out->folders.swap(m_listing.folders);
    out->items.swap(m_listing.items);
}

ItemListing ScanItemFolder(const std::string& relative, const std::vector<Drive>& drives)
{
    ScanFolderJob job;
    job.Start(relative, drives);
    while (!job.Finished())
        job.Step();
    ItemListing listing;
    job.TakeListing(&listing);
    return listing;
}

IndexFoldersJob::IndexFoldersJob()
{
}

void IndexFoldersJob::Start()
{
    m_pending.clear();
    m_index.clear();
    m_pending.push_back("");
}

void IndexFoldersJob::Step()
{
    if (m_pending.empty())
        return;
    std::string relative = m_pending.back();
    m_pending.pop_back();
    std::vector<std::string> folders = ListFolder(FullPath(relative), true);
    for (size_t i = 0; i < folders.size(); i++)
        m_index.push_back(Join(relative, folders[i]));
    for (size_t i = folders.size(); i-- > 0;)
        m_pending.push_back(Join(relative, folders[i]));
}

std::vector<std::string> IndexItemFolders()
{
    IndexFoldersJob job;
    job.Start();
    while (!job.Finished())
        job.Step();
    std::vector<std::string> index;
    job.TakeIndex(&index);
    return index;
}

static std::vector<std::string> SplitWords(const std::string& query)
{
    std::vector<std::string> words;
    std::string lowerQuery = Lower(query);
    size_t start = 0;
    while (start < lowerQuery.size())
    {
        size_t end = lowerQuery.find(' ', start);
        if (end == std::string::npos)
            end = lowerQuery.size();
        if (end > start)
            words.push_back(lowerQuery.substr(start, end - start));
        start = end + 1;
    }
    return words;
}

static bool MatchesAllWords(const std::string& text, const std::vector<std::string>& words)
{
    std::string lower = Lower(text);
    for (size_t w = 0; w < words.size(); w++)
        if (lower.find(words[w]) == std::string::npos)
            return false;
    return true;
}

std::vector<std::string> SearchFolders(const std::vector<std::string>& index, const std::string& query)
{
    std::vector<std::string> words = SplitWords(query);
    std::vector<std::string> matches;
    if (words.empty())
        return matches;
    for (size_t i = 0; i < index.size(); i++)
        if (MatchesAllWords(FolderName(index[i]), words))
            matches.push_back(index[i]);
    std::sort(matches.begin(), matches.end(), FolderPathLess);
    return matches;
}

std::vector<int> SearchItems(const std::vector<Item>& items, const std::string& query)
{
    std::vector<std::string> words = SplitWords(query);
    std::vector<int> matches;
    if (words.empty())
        return matches;
    for (size_t i = 0; i < items.size(); i++)
        if (MatchesAllWords(items[i].name, words))
            matches.push_back((int)i);
    return matches;
}

bool InstallItemFile(const std::string& path, const std::vector<u64>& licensees, const Drive& drive,
                     std::string* error)
{
    std::string source = FullPath(path);
    std::vector<u8> data;
    if (!ReadWholeFile(source, &data) || data.empty())
    {
        *error = "cannot read the file";
        return false;
    }
    if (!AvatarItemValidate(&data[0], (u32)data.size(), error))
        return false;

    // XUIDs an installed copy already has (a profile that isn't around now) stay.
    AvatarPatchOptions options = PatchOptions(licensees);
    std::vector<u64> others =
        InstalledLicensees(InstalledFolder(drive) + AvatarItemPatchedFileName(&data[0], kAvatarDefaultTitleId));
    for (size_t i = 0; i < others.size(); i++)
        AddUnique(&options.extraXuids, others[i]);
    if (!AvatarItemPatch(&data[0], (u32)data.size(), options, error))
        return false;

    std::string target = drive.root + "\\" + ContentFolder() + "\\" + AvatarItemFileName(&data[0]);
    if (!MakeDirs(drive.root, ContentFolder()) || !WriteWholeFile(target, &data[0], (u32)data.size()))
    {
        *error = "cannot write to the Content folder on " + drive.name;
        return false;
    }
    return true;
}

bool UninstallItemFile(const std::string& installedName, const Drive& drive, std::string* error)
{
    std::string target = InstalledFolder(drive) + installedName;
    if (!PathExists(target))
        return true;
    if (!DeleteFile(target))
    {
        *error = "cannot remove from " + drive.name;
        return false;
    }
    xsdk_log_write("uninstall: removed %s", target.c_str());
    return true;
}

static void AddFailure(InstallAllResult* result, const std::string& name, const std::string& error)
{
    result->failed++;
    if (result->errors.size() < kMaxReportedErrors)
        result->errors.push_back(name + ": " + error);
}

InstallAllJob::InstallAllJob() : m_next(0)
{
    m_result.installed = 0;
    m_result.failed = 0;
}

void InstallAllJob::Start(const std::string& relative, const std::vector<u64>& licensees, const Drive& drive)
{
    *this = InstallAllJob();
    m_licensees = licensees;
    m_drive = drive;
    m_folders.push_back(relative);
    xsdk_log_write("unlock all: \"%s\" to %s", relative.c_str(), drive.name.c_str());
}

void InstallAllJob::Step()
{
    if (!m_folders.empty())
    {
        // A folder's files, then its subfolders one by one, depth first: the
        // first subfolder goes on the stack last, so it's listed next.
        std::string relative = m_folders.back();
        m_folders.pop_back();
        std::string full = FullPath(relative);
        std::vector<std::string> files = ListFolder(full, false);
        for (size_t i = 0; i < files.size(); i++)
            m_files.push_back(Join(relative, files[i]));
        std::vector<std::string> folders = ListFolder(full, true);
        for (size_t i = folders.size(); i-- > 0;)
            m_folders.push_back(Join(relative, folders[i]));
        if (m_folders.empty())
            xsdk_log_write("unlock all: %d files", (int)m_files.size());
        return;
    }
    if (m_next >= m_files.size())
        return;

    const std::string& path = m_files[m_next++];
    std::vector<u8> header;
    StfsHeader h;
    if (ReadAvatarItemHeader(path, &header, &h))   // otherwise not an item, as in the listing
    {
        std::string error;
        if (InstallItemFile(path, m_licensees, m_drive, &error))
            m_result.installed++;
        else
            AddFailure(&m_result, FolderName(path), error);
    }
    if (m_next % kLogEveryFiles == 0 || m_next == m_files.size())
        xsdk_log_write("unlock all: %d / %d files, %d unlocked, %d failed", (int)m_next, (int)m_files.size(),
                       m_result.installed, m_result.failed);
}

RelicenseInstalledJob::RelicenseInstalledJob() : m_driveNext(0), m_next(0)
{
    m_result.updated = 0;
    m_result.skipped = 0;
    m_result.failed = 0;
}

void RelicenseInstalledJob::Start(const std::vector<u64>& licensees, const std::vector<Drive>& drives)
{
    *this = RelicenseInstalledJob();
    m_licensees = licensees;
    m_drives = drives;
    xsdk_log_write("relicense: %d licensees across %d drives", (int)licensees.size(), (int)drives.size());
}

void RelicenseInstalledJob::Step()
{
    if (m_driveNext < m_drives.size())
    {
        std::string folder = InstalledFolder(m_drives[m_driveNext++]);
        std::vector<std::string> files = ListFolder(folder, false);
        for (size_t i = 0; i < files.size(); i++)
            m_files.push_back(folder + files[i]);
        if (m_driveNext >= m_drives.size())
            xsdk_log_write("relicense: %d installed files", (int)m_files.size());
        return;
    }
    if (m_next >= m_files.size())
        return;

    const std::string& path = m_files[m_next++];
    if (InstalledFor(path, m_licensees))
    {
        m_result.skipped++;
        return;
    }
    std::vector<u8> data;
    std::string error;
    if (!ReadWholeFile(path, &data) || data.empty())
        error = "cannot read the file";
    else if (AvatarItemValidate(&data[0], (u32)data.size(), &error))
    {
        AvatarPatchOptions options = PatchOptions(m_licensees);
        std::vector<u64> existing = InstalledLicensees(path);
        for (size_t i = 0; i < existing.size(); i++)
            AddUnique(&options.extraXuids, existing[i]);
        if (AvatarItemPatch(&data[0], (u32)data.size(), options, &error))
        {
            if (!WriteWholeFile(path, &data[0], (u32)data.size()))
                error = "cannot write the updated file";
        }
    }
    if (error.empty())
        m_result.updated++;
    else
    {
        m_result.failed++;
        if (m_result.errors.size() < kMaxReportedErrors)
            m_result.errors.push_back(FolderName(path) + ": " + error);
    }
    if (m_next % kLogEveryFiles == 0 || m_next == m_files.size())
        xsdk_log_write("relicense: %d / %d, %d updated, %d skipped, %d failed", (int)m_next, (int)m_files.size(),
                       m_result.updated, m_result.skipped, m_result.failed);
}
