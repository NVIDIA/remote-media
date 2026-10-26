#pragma once

// Isolated BMC-reboot persistence module for remote-media.
//
// Design goals:
//   * Standalone: policy and descriptor storage do not depend on the FSM.
//   * Generic state directory (/var/lib/virtual-media/persist), not a
//     platform-specific (BF*/host-settings) path. The systemd unit declares
//     StateDirectory=virtual-media/persist so the kernel creates and owns
//     it 0700 root:root on first boot.
//   * Eligibility: a file:// or https:// mount is persisted only
//     when the slot's EjectPolicy is "Persistent" and the mount supplied no
//     credentials. A per-slot policy override takes precedence over the
//     default in /etc/virtual-media.json. Neither changing the policy nor
//     migrating a saved mount writes to the shipped configuration.
//   * Durable writes (tmp + fsync, rename, directory fsync) so a power loss
//     mid-save leaves either the old or the new file, never a half-written one.
//   * Self-healing reads: any state file that fails to parse, has the
//     wrong SchemaVersion, or has an empty / non-persistable ImageURL is
//     silently dropped by loadState() so a corrupted entry never bricks
//     startup replay.
//
// On-disk filename layout:
//   /var/lib/virtual-media/persist/<slot>.json
//   /var/lib/virtual-media/persist/<slot>.policy

#include "logger.hpp"
#include "utils.hpp"

#include <nlohmann/json.hpp>

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace persistence
{

namespace fs = std::filesystem;

// Default state directory. Override in tests via setStateDir(). The systemd
// unit pairs this with StateDirectory=virtual-media/persist so root:root 0700
// is provisioned automatically on every boot.
inline constexpr std::string_view defaultStateDir =
    "/var/lib/virtual-media/persist";

// Schema version for on-disk state files. Bump on incompatible changes;
// loadState() then drops mismatched files instead of mis-parsing them.
inline constexpr int stateSchemaVersion = 1;

// Only mount descriptors use .json; enumeration must ignore policy files.
inline constexpr std::string_view stateFileSuffix = ".json";

// The only EjectPolicy value that makes a mount persistent.
inline constexpr std::string_view ejectPolicyPersistent = "Persistent";

struct SavedMount
{
    std::string slot;
    std::string imageUrl;
    bool rw = false;
    // Replayed into MountPointStateMachine::verifyCertificate so an HTTPS
    // mount does not come back with TLS verification disabled.
    bool verifyCertificate = false;
};

// Mutable singleton so tests can redirect the directory at a tmp path
// without touching the filesystem path constant.
inline fs::path& stateDirRef()
{
    static fs::path dir{defaultStateDir};
    return dir;
}

inline const fs::path& stateDir()
{
    return stateDirRef();
}

inline void setStateDir(const fs::path& dir)
{
    stateDirRef() = dir;
}

inline fs::path stateFile(const std::string& slot)
{
    return stateDir() / (slot + std::string{stateFileSuffix});
}

inline fs::path ejectPolicyFile(const std::string& slot)
{
    if (slot.empty() || slot.contains('/') || slot.contains('\0'))
    {
        return {};
    }
    return stateDir() / (slot + ".policy");
}

inline bool ensureStateDir()
{
    std::error_code ec;
    fs::create_directories(stateDir(), ec);
    if (ec)
    {
        LogMsg(Logger::Error, "[persistence] cannot create ", stateDir(),
               ": ", ec.message());
        return false;
    }
    // Best-effort owner-only permissions; harmless if the filesystem doesn't
    // honor the call (e.g. an in-test tmpfs already created by the harness).
    fs::permissions(stateDir(), fs::perms::owner_all,
                    fs::perm_options::replace, ec);
    return true;
}

// Accepts file:// and https:// URLs that cannot carry a secret:
// URL-embedded userinfo (scheme://user:pass@...) always fails closed, and a
// remote URL with a query or fragment (e.g. a pre-signed ?token=...) is
// rejected too. A file:// query/fragment is just part of a local path.
//
// Used by both shouldPersist() and loadState(), so a secret-bearing URL is
// neither written nor replayed.
inline bool isPersistableUrl(std::string_view imageUrl)
{
    if (utils::hasEmbeddedUrlCredentials(imageUrl))
    {
        return false;
    }
    if (utils::isFileUrl(imageUrl))
    {
        return true;
    }
    // SMB mount(2) blocks the event loop before replay can poll for a timeout.
    return utils::isHttpsUrl(imageUrl) &&
           !utils::hasUrlQueryOrFragment(imageUrl);
}

// Save-hook eligibility, the same for file:// and https://: the slot's
// EjectPolicy is "Persistent", the mount was not authenticated through D-Bus
// credentials (those would end up on disk), and the URL cannot carry a secret.
inline bool shouldPersist(bool ejectPolicyPersistent, bool hasCredentials,
                          std::string_view imageUrl)
{
    return ejectPolicyPersistent && !hasCredentials &&
           isPersistableUrl(imageUrl);
}

// fsync(2) a file or directory. ofstream flush()/close() only reaches the
// page cache; this is what makes the bytes and the directory entry durable.
inline bool fsyncPath(const fs::path& path)
{
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
    {
        LogMsg(Logger::Error, "[persistence] cannot open ", path.string(),
               " for fsync: errno=", errno);
        return false;
    }
    const int rc = ::fsync(fd);
    const int err = errno;
    ::close(fd);
    if (rc != 0)
    {
        LogMsg(Logger::Error, "[persistence] fsync ", path.string(),
               " failed: errno=", err);
        return false;
    }
    return true;
}

// Durable file write. Writes <target>.tmp and fsyncs it, rename(2)s it over
// the target (atomic on the same filesystem), then fsyncs the directory so the
// rename itself survives power loss. Returns false, after logging, only if the
// target was not replaced: once the rename succeeds every reader sees the new
// content, so a failed directory fsync is only logged and true is returned.
inline bool writeFileDurably(const fs::path& target, const std::string& content)
{
    fs::path tmp = target;
    tmp += ".tmp";

    {
        std::ofstream out(tmp, std::ios::trunc | std::ios::binary);
        if (!out)
        {
            LogMsg(Logger::Error, "[persistence] cannot open ", tmp.string(),
                   " for write: errno=", errno);
            return false;
        }
        out << content;
        out.flush();
        out.close();
        if (!out)
        {
            LogMsg(Logger::Error, "[persistence] write failed for ",
                   tmp.string());
            std::error_code ec;
            fs::remove(tmp, ec);
            return false;
        }
    }

    std::error_code ec;
    if (!fsyncPath(tmp))
    {
        fs::remove(tmp, ec);
        return false;
    }

    fs::rename(tmp, target, ec);
    if (ec)
    {
        LogMsg(Logger::Error, "[persistence] rename ", tmp.string(), " -> ",
               target.string(), " failed: ", ec.message());
        fs::remove(tmp, ec);
        return false;
    }

    const fs::path dir =
        target.has_parent_path() ? target.parent_path() : fs::path{"."};
    if (!fsyncPath(dir))
    {
        LogMsg(Logger::Warning, "[persistence] ", target.string(),
               " was replaced but may not survive a power loss");
    }
    return true;
}

// Reject ineligible URLs even if a caller bypasses the save hook.
// Persistence failures do not fail the mount itself.
inline bool writeState(const std::string& slot, const std::string& imageUrl,
                       bool rw, bool verifyCertificate = false)
{
    if (!isPersistableUrl(imageUrl) || !ensureStateDir())
    {
        return false;
    }

    nlohmann::json j;
    j["SchemaVersion"] = stateSchemaVersion;
    j["Slot"] = slot;
    j["ImageURL"] = imageUrl;
    j["RW"] = rw;
    j["VerifyCertificate"] = verifyCertificate;

    if (!writeFileDurably(stateFile(slot), j.dump()))
    {
        return false;
    }
    LogMsg(Logger::Info, "[persistence] saved state for slot '", slot,
           "' (image=", imageUrl, ", rw=", rw,
           ", verifyCertificate=", verifyCertificate, ")");
    return true;
}

// Only a missing override falls back to the image default. An unreadable
// or invalid override could be an opt-out, so never treat it as missing.
inline std::optional<bool> loadEjectPolicy(const std::string& slot,
                                           const nlohmann::json& mountPoint)
{
    const fs::path file = ejectPolicyFile(slot);
    if (file.empty())
    {
        return false;
    }
    std::error_code ec;
    const auto status = fs::symlink_status(file, ec);
    nlohmann::json policy;
    if (ec == std::errc::no_such_file_or_directory ||
        (!ec && !fs::exists(status)))
    {
        const auto it = mountPoint.find("EjectPolicy");
        if (it == mountPoint.end())
        {
            return std::nullopt;
        }
        policy = *it;
    }
    else if (!ec && fs::is_regular_file(status))
    {
        std::ifstream in(file);
        if (in)
        {
            policy = nlohmann::json::parse(in, nullptr, false);
        }
    }

    const auto* value = policy.get_ptr<const std::string*>();
    if (!value || (!value->empty() && *value != ejectPolicyPersistent))
    {
        LogMsg(Logger::Error,
               "[persistence] invalid or unreadable EjectPolicy for slot '",
               slot, "'; disabling replay");
        return false;
    }
    return *value == ejectPolicyPersistent;
}

// Persist only the policy, not a copy of the image's MountPoints entry.
// The JSON string "" is an explicit opt-out, distinct from a missing file.
inline bool saveEjectPolicy(const std::string& slot, std::string_view policy)
{
    const fs::path file = ejectPolicyFile(slot);
    if (file.empty() || (!policy.empty() && policy != ejectPolicyPersistent) ||
        !ensureStateDir())
    {
        return false;
    }
    return writeFileDurably(file, nlohmann::json(policy).dump());
}

// Delete the persisted entry for a slot. Returns true if either the file was
// removed or it was already absent (the common case on a never-persisted
// slot). Logging is intentionally quiet on the absent-file path.
inline bool clearState(const std::string& slot)
{
    const fs::path target = stateFile(slot);
    std::error_code ec;
    const bool removed = fs::remove(target, ec);
    if (ec)
    {
        LogMsg(Logger::Error, "[persistence] failed to remove ",
               target.string(), ": ", ec.message());
        return false;
    }
    if (removed)
    {
        LogMsg(Logger::Info, "[persistence] cleared state for slot '", slot,
               "'");
    }
    return true;
}

// Read and validate one slot's saved state. Self-heals by deleting any file
// that fails validation; that way a future writeState starts from a clean
// slate and enumerate{...}() never resurfaces bad entries.
inline std::optional<SavedMount> loadState(const std::string& slot)
{
    const fs::path p = stateFile(slot);
    std::ifstream in(p, std::ios::binary);
    if (!in)
    {
        return std::nullopt;
    }

    auto dropFile = [&p](const char* reason) {
        std::error_code ec;
        fs::remove(p, ec);
        LogMsg(Logger::Error, "[persistence] dropped ", p.string(), ": ",
               reason);
    };

    try
    {
        const auto j = nlohmann::json::parse(in, nullptr,
                                             /*allow_exceptions*/ true);
        const int ver = j.value("SchemaVersion", 0);
        if (ver != stateSchemaVersion)
        {
            dropFile("unknown SchemaVersion");
            return std::nullopt;
        }
        SavedMount sm;
        sm.slot = j.value("Slot", slot);
        sm.imageUrl = j.value("ImageURL", std::string{});
        sm.rw = j.value("RW", false);
        // Absent in descriptors written before remote persistence; false
        // matches the old replay behavior for those (file:// only).
        sm.verifyCertificate = j.value("VerifyCertificate", false);
        if (sm.slot != slot)
        {
            dropFile("slot mismatch");
            return std::nullopt;
        }
        if (sm.imageUrl.empty())
        {
            dropFile("empty ImageURL");
            return std::nullopt;
        }
        if (!isPersistableUrl(sm.imageUrl))
        {
            // Never written by this build; drop rather than replay a URL
            // that may carry a secret or uses an unsupported scheme.
            dropFile("unsupported URL scheme for persistence");
            return std::nullopt;
        }
        return sm;
    }
    catch (const nlohmann::json::exception& e)
    {
        dropFile(e.what());
        return std::nullopt;
    }
}

// Walk the state directory once at service start and return all parseable
// SavedMount entries. Files that fail validation are removed as a side
// effect of loadState(), so subsequent boots replay only known-good slots.
inline std::vector<SavedMount> enumerateSavedSlots()
{
    std::vector<SavedMount> out;
    std::error_code ec;
    if (!fs::exists(stateDir(), ec))
    {
        return out;
    }
    for (const auto& entry : fs::directory_iterator(stateDir(), ec))
    {
        if (ec)
        {
            LogMsg(Logger::Error, "[persistence] iterate ", stateDir(),
                   " failed: ", ec.message());
            return out;
        }
        if (!entry.is_regular_file())
        {
            continue;
        }
        const std::string filename = entry.path().filename().string();
        if (filename.size() <= stateFileSuffix.size())
        {
            continue;
        }
        if (filename.compare(filename.size() - stateFileSuffix.size(),
                             stateFileSuffix.size(), stateFileSuffix) != 0)
        {
            continue;
        }
        std::string slot =
            filename.substr(0, filename.size() - stateFileSuffix.size());
        if (auto sm = loadState(slot))
        {
            out.push_back(std::move(*sm));
        }
    }
    return out;
}

} // namespace persistence
