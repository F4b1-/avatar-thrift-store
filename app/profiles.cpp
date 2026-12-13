#include "profiles.h"

#include "kernel_extra.h"
#include "storage.h"
#include "../core/avatar_item.h"
#include "../core/stfs.h"

#include "xsdk/log.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>

// Profiles live in Content\<offline xuid>\FFFE07D1\00010000\<offline xuid>.
static const char* kProfileSubfolder = "\\FFFE07D1\\00010000\\";

// XamUserLogon's flags (kernel_extra.h): RemoveUser, and NoPopupNotification,
// as XeLive's sign-out passes it, so the system shows no "signed out" notification.
static const u32 kLogonRemoveUser = 0x08;
static const u32 kLogonNoPopupNotification = 0x20;
// How long SignOutProfile waits for the profile to be signed out and its file free, checking this often.
static const int kSignOutWaitMs = 10000;
static const int kSignOutPollMs = 250;

static bool IsOfflineXuidName(const std::string& name)
{
    if (name.size() != 16 || name[0] != 'E')
        return false;
    for (size_t i = 0; i < name.size(); i++)
        if (!isxdigit((unsigned char)name[i]))
            return false;
    return true;
}

// What the system reports for a signed-in user.
struct SignedInInfo
{
    std::string gamertag;
    u64 offlineXuid;    // E..., the one the profile's folder is named after
    u64 onlineXuid;     // 0 if it has none
};

// Asks with both XUID flags, 1 and 2, and sorts the answers by range: E... is
// the offline XUID, anything else non-zero the online one. Which flag asks for
// which isn't documented anywhere we could check (Xenia ignores the flags), and
// taking flag 1 for the offline XUID made a signed-in activated profile miss
// its own folder. False if the user isn't signed in.
static bool GetSignedInInfo(u32 user, SignedInInfo* out)
{
    out->gamertag.clear();
    out->offlineXuid = 0;
    out->onlineXuid = 0;
    bool signedIn = false;
    for (u32 flags = 1; flags <= 2; flags++)
    {
        XUserSigninInfo info;
        memset(&info, 0, sizeof info);
        if (XamUserGetSigninInfo(user, flags, &info) != 0 || info.signinState == 0)
            continue;
        signedIn = true;
        info.name[sizeof info.name - 1] = 0;
        out->gamertag = info.name;
        if ((info.xuid >> 60) == 0xE)
            out->offlineXuid = info.xuid;
        else if (IsOnlineXuid(info.xuid))
            out->onlineXuid = info.xuid;
    }
    return signedIn;
}

// Matches the XUID or the gamertag, so a profile in use is caught even if one
// of the two isn't what the console reports.
static bool IsSignedIn(u64 offlineXuid, const std::string& gamertag)
{
    for (u32 user = 0; user < 4; user++)
    {
        SignedInInfo info;
        if (GetSignedInInfo(user, &info) && (info.offlineXuid == offlineXuid || info.gamertag == gamertag))
            return true;
    }
    return false;
}

// The signed-in user with this offline XUID: its gamertag, and the online XUID
// the system reports for it (0 if none). False if it isn't signed in.
static bool SignedInUser(u64 offlineXuid, std::string* gamertag, u64* onlineXuid)
{
    for (u32 user = 0; user < 4; user++)
    {
        SignedInInfo info;
        if (!GetSignedInInfo(user, &info) || info.offlineXuid != offlineXuid)
            continue;
        *gamertag = info.gamertag;
        *onlineXuid = info.onlineXuid;
        return true;
    }
    return false;
}

// Fills an entry with what the system reports for a signed-in profile, for
// when its file can't be read; false if that profile isn't signed in.
static bool FillFromSystem(ProfileEntry* entry, u64 offlineXuid)
{
    entry->info.offlineXuid = offlineXuid;
    entry->info.onlineXuid = 0;
    entry->info.reservedFlags = 0;
    entry->info.signatureValid = true;
    entry->info.kind = kProfileOffline;
    if (!SignedInUser(offlineXuid, &entry->info.gamertag, &entry->info.onlineXuid))
        return false;
    entry->signedIn = true;
    if (entry->info.onlineXuid != 0)
        entry->info.kind = entry->info.onlineXuid == kSharedOnlineXuid ? kProfileActivated : kProfileLive;
    return true;
}

static bool ContainsIgnoringCase(const std::vector<std::string>& names, const std::string& name)
{
    for (size_t i = 0; i < names.size(); i++)
        if (names[i].size() == name.size() && strncasecmp(names[i].c_str(), name.c_str(), name.size()) == 0)
            return true;
    return false;
}

static std::string FindLatestBackupIn(const std::vector<std::string>& files, u64 offlineXuid)
{
    if (offlineXuid == 0)
        return "";
    char prefix[20];
    snprintf(prefix, sizeof prefix, "%016llX_", (unsigned long long)offlineXuid);
    size_t prefixLen = strlen(prefix);
    int bestNum = -1;
    std::string bestName;
    for (size_t i = 0; i < files.size(); i++)
    {
        const std::string& name = files[i];
        if (name.size() <= prefixLen || strncasecmp(name.c_str(), prefix, prefixLen) != 0)
            continue;
        int n = 0;
        bool valid = true;
        for (size_t c = prefixLen; c < name.size() && valid; c++)
        {
            if (!isdigit((unsigned char)name[c]))
                valid = false;
            else
                n = n * 10 + (name[c] - '0');
        }
        if (valid && n > bestNum)
        {
            bestNum = n;
            bestName = name;
        }
    }
    return bestName.empty() ? "" : "game:\\Backups\\" + bestName;
}

std::string LatestProfileBackup(u64 offlineXuid)
{
    return FindLatestBackupIn(ListFolder("game:\\Backups", false), offlineXuid);
}

ScanProfilesJob::ScanProfilesJob() : m_driveNext(0), m_ownerNext(0), m_finished(true)
{
}

void ScanProfilesJob::Start()
{
    *this = ScanProfilesJob();
    m_backupFiles = ListFolder("game:\\Backups", false);
    m_drives = AvailableDrives();
    m_finished = false;
}

void ScanProfilesJob::Step()
{
    if (m_finished)
        return;
    if (m_ownerNext < m_owners.size())
    {
        const std::string& owner = m_owners[m_ownerNext++];
        if (!IsOfflineXuidName(owner))
            return;
        // Found by listing its folder, not by asking for the file: the system
        // holds a signed-in profile's file open, and then even a query of its
        // attributes (stat) can fail.
        std::string folder = m_currentDrive.root + "\\Content\\" + owner + kProfileSubfolder;
        if (!ContainsIgnoringCase(ListFolder(folder, false), owner))
            return;   // a folder of saves without a profile
        ProfileEntry entry;
        entry.drive = m_currentDrive.name;
        entry.path = folder + owner;
        entry.signedIn = false;
        u64 offlineXuid = 0;
        ParseHex64(owner.c_str(), &offlineXuid);
        m_folderXuids.push_back(offlineXuid);
        std::vector<u8> data;
        if (ReadWholeFile(entry.path, &data) && !data.empty())
        {
            if (ProfileInspect(&data[0], (u32)data.size(), &entry.info, &entry.error))
                entry.signedIn = IsSignedIn(entry.info.offlineXuid, entry.info.gamertag) ||
                                 IsSignedIn(offlineXuid, entry.info.gamertag);
            else
                entry.info.gamertag = owner;
            entry.latestBackup = FindLatestBackupIn(m_backupFiles, entry.info.offlineXuid ? entry.info.offlineXuid : offlineXuid);
            m_profiles.push_back(entry);
            return;
        }
        if (!FillFromSystem(&entry, offlineXuid))
        {
            entry.info.gamertag = owner;
            entry.error = "cannot read the profile";
        }
        entry.latestBackup = FindLatestBackupIn(m_backupFiles, offlineXuid);
        xsdk_log_write("profiles: %s can't be read%s", entry.path.c_str(), entry.signedIn ? " (signed in)" : "");
        m_profiles.push_back(entry);
        return;
    }
    if (m_driveNext < m_drives.size())
    {
        m_currentDrive = m_drives[m_driveNext++];
        m_owners = ListFolder(m_currentDrive.root + "\\Content", true);
        m_ownerNext = 0;
        return;
    }

    // Signed-in profiles the scan didn't find (stored somewhere it doesn't look)
    // are listed from what the system reports.
    for (u32 user = 0; user < 4; user++)
    {
        SignedInInfo info;
        if (!GetSignedInInfo(user, &info))
            continue;
        xsdk_log_write("profiles: user %u signed in: %s, offline %016llX, online %016llX", (unsigned)user,
                       info.gamertag.c_str(), (unsigned long long)info.offlineXuid, (unsigned long long)info.onlineXuid);
        // Already listed if its folder, its header's XUID or its gamertag matches.
        bool listed = false;
        for (size_t i = 0; i < m_profiles.size() && !listed; i++)
            listed = (info.offlineXuid != 0 && (m_folderXuids[i] == info.offlineXuid ||
                                                m_profiles[i].info.offlineXuid == info.offlineXuid)) ||
                     m_profiles[i].info.gamertag == info.gamertag;
        if (listed || info.offlineXuid == 0)
            continue;
        ProfileEntry entry;
        entry.drive = "Signed in";
        entry.signedIn = false;
        if (FillFromSystem(&entry, info.offlineXuid))
        {
            xsdk_log_write("profiles: signed-in %s not found on the drives", entry.info.gamertag.c_str());
            m_profiles.push_back(entry);
            m_folderXuids.push_back(info.offlineXuid);
        }
    }
    m_finished = true;
}

std::vector<ProfileEntry> ScanProfiles()
{
    ScanProfilesJob job;
    job.Start();
    while (!job.Finished())
        job.Step();
    std::vector<ProfileEntry> profiles;
    job.TakeProfiles(&profiles);
    return profiles;
}

std::vector<u64> SignedInOnlineXuids()
{
    std::vector<u64> xuids;
    for (u32 user = 0; user < 4; user++)
    {
        SignedInInfo info;
        if (GetSignedInInfo(user, &info) && info.onlineXuid != 0)
            xuids.push_back(info.onlineXuid);
    }
    return xuids;
}

int FirstSignedInUser(std::string* gamertag)
{
    for (u32 user = 0; user < 4; user++)
    {
        SignedInInfo info;
        if (!GetSignedInInfo(user, &info))
            continue;
        *gamertag = info.gamertag;
        return (int)user;
    }
    return -1;
}

bool FindSignedInOfflineProfile(const std::vector<ProfileEntry>& profiles, ProfileEntry* out)
{
    for (size_t i = 0; i < profiles.size(); i++)
    {
        const ProfileEntry& p = profiles[i];
        if (p.signedIn && p.error.empty() && p.info.kind == kProfileOffline && !p.path.empty())
        {
            *out = p;
            return true;
        }
    }
    return false;
}

static void SleepMs(int ms)
{
    struct timespec interval = { ms / 1000, (long)(ms % 1000) * 1000000 };
    nanosleep(&interval, NULL);
}

bool SignOutProfile(const ProfileEntry& entry, std::string* error)
{
    // The XUID goes in the profile's own slot, in case the system goes by the
    // slot rather than the list (XeLive's calls do).
    static u64 xuids[4];
    memset(xuids, 0, sizeof xuids);
    for (u32 user = 0; user < 4; user++)
    {
        SignedInInfo info;
        if (GetSignedInInfo(user, &info) && info.offlineXuid == entry.info.offlineXuid)
            xuids[user] = entry.info.offlineXuid;
    }
    bool found = false;
    for (u32 user = 0; user < 4; user++)
        found = found || xuids[user] != 0;
    if (!found)
        xuids[0] = entry.info.offlineXuid;   // only matched by gamertag: let the system look it up
    u32 result = XamUserLogon(xuids, kLogonRemoveUser | kLogonNoPopupNotification, NULL);
    xsdk_log_write("sign out %s: XamUserLogon returned 0x%08X", entry.info.gamertag.c_str(), (unsigned)result);

    // Signed out isn't enough: the system may hold the file a little longer.
    std::vector<u8> data;
    for (int waited = 0; waited <= kSignOutWaitMs; waited += kSignOutPollMs)
    {
        if (!IsSignedIn(entry.info.offlineXuid, entry.info.gamertag) && ReadWholeFile(entry.path, &data) &&
            !data.empty())
        {
            xsdk_log_write("sign out %s: file free after %d ms", entry.info.gamertag.c_str(), waited);
            return true;
        }
        SleepMs(kSignOutPollMs);
    }
    char code[16];
    snprintf(code, sizeof code, "0x%08X", (unsigned)result);
    if (IsSignedIn(entry.info.offlineXuid, entry.info.gamertag))
        *error = std::string("not signed out (") + code + ")";
    else
        *error = "signed out, but its file is still in use";
    xsdk_log_write("sign out %s: %s", entry.info.gamertag.c_str(), error->c_str());
    return false;
}

u32 LaunchAvatarEditor(int user)
{
    xsdk_log_write("avatar editor: launching for user %d", user);
    u32 result = XamLaunchAvatarEditor((u32)user, 0, 0);
    xsdk_log_write("avatar editor: XamLaunchAvatarEditor returned 0x%08X", (unsigned)result);
    return result;
}

static std::string BackupPath(const ProfileEntry& entry)
{
    char xuid[17];
    snprintf(xuid, sizeof xuid, "%016llX", (unsigned long long)entry.info.offlineXuid);
    for (int n = 1;; n++)
    {
        char name[64];
        snprintf(name, sizeof name, "game:\\Backups\\%s_%d", xuid, n);
        if (!PathExists(name))
            return name;
    }
}

ActivateResult ActivateProfile(const ProfileEntry& entry, bool repairHashes, ProfileHashState* hashes,
                               std::string* backupPath, std::string* error)
{
    // Read it again: the list may be older than the file.
    std::vector<u8> data;
    ProfileInfo info;
    if (!ReadWholeFile(entry.path, &data) || data.empty() ||
        !ProfileInspect(&data[0], (u32)data.size(), &info, error))
    {
        if (error->empty()) *error = "cannot read the profile";
        return kActivateFailed;
    }
    if (info.kind != kProfileOffline)
    {
        *error = info.kind == kProfileActivated ? "the profile is already activated" : "this is an Xbox Live profile";
        return kActivateFailed;
    }
    if (IsSignedIn(info.offlineXuid, info.gamertag))
    {
        *error = "sign " + info.gamertag + " out first";
        return kActivateFailed;
    }

    // Stale hashes would fail the check after the rewrite, and repairing them
    // accepts data that may be damaged, so that's the user's choice.
    if (!ProfileCheckHashes(&data[0], (u32)data.size(), hashes, error))
        return kActivateFailed;
    if (hashes->needsRepair)
    {
        xsdk_log_write("activate: %u stale blocks, %u stale tables, repairable %d", (unsigned)hashes->staleBlocks,
                       (unsigned)hashes->staleTables, (int)hashes->repairable);
        if (!hashes->repairable)
        {
            *error = "its hashes can't be repaired safely, nothing was changed";
            return kActivateFailed;
        }
        if (!repairHashes)
            return kActivateNeedsRepair;
    }

    *backupPath = BackupPath(entry);
    if (!MakeDirs("game:", "Backups") || !WriteWholeFile(*backupPath, &data[0], (u32)data.size()))
    {
        *error = "cannot write the backup, nothing was changed";
        return kActivateFailed;
    }

    if (hashes->needsRepair && !ProfileRepairHashes(&data[0], (u32)data.size(), error))
        return kActivateFailed;
    if (!ProfileSetOnlineXuid(&data[0], (u32)data.size(), kSharedOnlineXuid, true, error))
        return kActivateFailed;

    u8 hash[20];
    StfsComputeSignedHash(&data[0], hash);
    // The kernel writes certificate and signature here; keep it 8-byte aligned.
    static u64 signature[(kStfsConsoleSignatureSize + 7) / 8];
    memset(signature, 0, sizeof signature);
    // What the return value means isn't confirmed on hardware, so it only goes
    // to the log; whether the signature verifies is what counts.
    u32 result = XeKeysConsolePrivateKeySign(hash, (u8*)signature);
    const u8* s = (const u8*)signature;
    bool empty = true;
    for (u32 i = 0; i < kStfsConsoleSignatureSize && empty; i++)
        empty = s[i] == 0;
    xsdk_log_write("activate: XeKeysConsolePrivateKeySign returned 0x%08X; cert %02X%02X%02X%02X, signature %02X%02X%02X%02X",
                   (unsigned)result, s[0], s[1], s[2], s[3], s[0x1A8], s[0x1A9], s[0x1AA], s[0x1AB]);
    if (empty)
    {
        char code[16];
        snprintf(code, sizeof code, "0x%08X", (unsigned)result);
        *error = std::string("the console returned no signature (") + code + "), nothing was changed";
        return kActivateFailed;
    }
    if (!ProfileApplyConsoleSignature(&data[0], (u32)data.size(), (const u8*)signature, error))
    {
        *error += ", nothing was changed";
        return kActivateFailed;
    }

    if (!WriteWholeFile(entry.path, &data[0], (u32)data.size()))
    {
        *error = "writing the profile failed; restore it from " + ShownPath(*backupPath);
        return kActivateFailed;
    }
    return kActivated;
}

bool RestoreProfileBackup(const ProfileEntry& entry, const std::string& backupPath, std::string* error)
{
    if (entry.path.empty())
    {
        *error = "profile file location is unknown";
        return false;
    }
    if (IsSignedIn(entry.info.offlineXuid, entry.info.gamertag))
    {
        *error = "sign " + entry.info.gamertag + " out first";
        return false;
    }
    std::vector<u8> data;
    if (!ReadWholeFile(backupPath, &data) || data.empty())
    {
        *error = "cannot read the backup file";
        return false;
    }
    ProfileInfo info;
    if (!ProfileInspect(&data[0], (u32)data.size(), &info, error))
    {
        if (error->empty()) *error = "backup file is not a valid profile";
        return false;
    }
    if (!WriteWholeFile(entry.path, &data[0], (u32)data.size()))
    {
        *error = "writing the profile failed";
        return false;
    }
    xsdk_log_write("restore: restored %s from %s", entry.info.gamertag.c_str(), backupPath.c_str());
    return true;
}
