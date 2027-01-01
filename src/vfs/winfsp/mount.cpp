// winfsp.h first: it sets up the inclusion of windows.h and ntstatus.h. WIN32_LEAN_AND_MEAN takes this type away from it.
typedef long* PNTSTATUS;
#include <winfsp/winfsp.h>

#include <sddl.h>
#include <shlobj.h>
#undef small  // Windows macro

#include <algorithm>
#include <atomic>
#include <format>

#include "platform/platform.hpp"
#include "vfs/mount.hpp"

namespace tgdisk {
namespace {

constexpr UINT16 allocation_unit = 4096;
// One thread per waiting read: without a network, they last 30 s and must not block the folders.
constexpr ULONG threads = 32;

struct Node {
    TgPath path;
    Entry entry;
    Handle handle = 0;         // files
    PVOID listing = nullptr;  // folders
};

std::string message(NTSTATUS status) {
    return std::system_category().message(static_cast<int>(FspWin32FromNtStatus(status)));
}

NTSTATUS to_status(Errc error) {
    switch (error) {
        case Errc::not_found: return STATUS_OBJECT_NAME_NOT_FOUND;
        case Errc::not_directory: return STATUS_NOT_A_DIRECTORY;
        case Errc::is_directory: return STATUS_FILE_IS_A_DIRECTORY;
        case Errc::read_only: return STATUS_MEDIA_WRITE_PROTECTED;
        case Errc::bad_handle: return STATUS_INVALID_HANDLE;
        case Errc::io: break;
    }
    return STATUS_IO_DEVICE_ERROR;
}

TgPath to_path(PCWSTR name) {
    auto text = utf8(name);
    std::ranges::replace(text, '\\', '/');
    return TgPath::parse(text);
}

// Tenths of a microsecond since 1601.
UINT64 to_filetime(std::int64_t ns) { return static_cast<UINT64>(ns / 100 + 116'444'736'000'000'000); }

void describe(const Entry& entry, FSP_FSCTL_FILE_INFO& info) {
    info = {};
    info.FileAttributes = entry.directory ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_ARCHIVE;
    info.FileSize = entry.size;
    info.AllocationSize = (entry.size + allocation_unit - 1) / allocation_unit * allocation_unit;
    info.CreationTime = to_filetime(entry.ctime_ns);
    info.LastAccessTime = info.LastWriteTime = info.ChangeTime = to_filetime(entry.mtime_ns);
    info.IndexNumber = static_cast<UINT64>(entry.ino);
}

[[noreturn]] void already_used(const std::string& point) {
    throw Error(std::format("{} is already in use: choose another letter with \"tgdisk set\"", point));
}

class WinFspMount : public Mount {
public:
    WinFspMount(FileSystemCore& core, const std::string& point, const std::string& label, std::uint64_t size)
        : core_(core), label_(std::filesystem::path(label).wstring()), size_(size) {
        label_.resize(std::min(label_.size(), std::size(FSP_FSCTL_VOLUME_INFO{}.VolumeLabel)));
        if (!NT_SUCCESS(FspLoad(nullptr)))
            throw Error("WinFsp is not installed: https://github.com/winfsp/winfsp/releases/latest");
        // Windows answers "access denied" for the letter of a real drive: better to say why.
        const bool letter = point.size() == 2 && point[1] == ':';
        if (letter && letter_in_use(point[0])) already_used(point);
        build_security();

        FSP_FSCTL_VOLUME_PARAMS params{};
        params.SectorSize = allocation_unit;
        params.SectorsPerAllocationUnit = 1;
        params.MaxComponentLength = 255;
        params.FileInfoTimeout = 1000;
        params.CasePreservedNames = 1;
        params.UnicodeOnDisk = 1;
        params.PersistentAcls = 1;
        params.ReadOnlyVolume = 1;
        params.PostCleanupWhenModifiedOnly = 1;
        params.FlushAndPurgeOnCleanup = 1;
        params.UmFileContextIsUserContext2 = 1;
        wcscpy_s(params.FileSystemName, L"tgdisk");

        static const auto operations = [] {
            FSP_FILE_SYSTEM_INTERFACE table{};
            table.GetVolumeInfo = get_volume_info;
            table.GetSecurityByName = get_security_by_name;
            // WinFsp opens nothing if these two are missing, even on a read-only volume.
            table.Create = [](FSP_FILE_SYSTEM*, PWSTR, UINT32, UINT32, UINT32, PSECURITY_DESCRIPTOR, UINT64, PVOID*,
                              FSP_FSCTL_FILE_INFO*) -> NTSTATUS { return STATUS_MEDIA_WRITE_PROTECTED; };
            table.Overwrite = [](FSP_FILE_SYSTEM*, PVOID, UINT32, BOOLEAN, UINT64, FSP_FSCTL_FILE_INFO*) -> NTSTATUS {
                return STATUS_MEDIA_WRITE_PROTECTED;
            };
            // Without it, Windows reports a successful permission change.
            table.SetSecurity = [](FSP_FILE_SYSTEM*, PVOID, SECURITY_INFORMATION, PSECURITY_DESCRIPTOR) -> NTSTATUS {
                return STATUS_MEDIA_WRITE_PROTECTED;
            };
            table.Open = open;
            table.Close = close;
            table.Read = read;
            table.GetFileInfo = get_file_info;
            table.GetSecurity = get_security;
            table.ReadDirectory = read_directory;
            return table;
        }();
        check(FspFileSystemCreate(const_cast<PWSTR>(L"" FSP_FSCTL_DISK_DEVICE_NAME), &params, &operations, &disk_),
              "cannot create the disk");
        disk_->UserContext = this;
        auto target = std::filesystem::path(point).make_preferred().wstring();
        const auto status = FspFileSystemSetMountPoint(disk_, target.data());
        if (status == STATUS_OBJECT_NAME_COLLISION) {
            release();
            already_used(point);
        }
        check(status, std::format("cannot mount on {}", point));
        check(FspFileSystemStartDispatcher(disk_, threads), "cannot start the disk");
        // Shortly after an unmount, Explorer can miss WinFsp's announcement and not show the disk.
        if (letter) SHChangeNotify(SHCNE_DRIVEADD, SHCNF_PATHW | SHCNF_FLUSHNOWAIT, (target + L'\\').c_str(), nullptr);
    }

    ~WinFspMount() override {
        FspFileSystemStopDispatcher(disk_);
        release();
    }

    void resize(std::uint64_t size) override { size_ = size; }

private:
    void release() {
        if (disk_) FspFileSystemDelete(disk_);
        LocalFree(security_);
    }

    void check(NTSTATUS status, const std::string& what) {
        if (NT_SUCCESS(status)) return;
        release();
        throw Error(std::format("{}: {}", what, message(status)));
    }

    // Read for the user of the session, nothing for the others.
    void build_security() {
        alignas(TOKEN_USER) std::byte user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
        DWORD size = 0;
        PWSTR sid = nullptr;
        bool done = GetTokenInformation(GetCurrentProcessToken(), TokenUser, user, sizeof(user), &size) &&
                    ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(user)->User.Sid, &sid);
        if (done) {
            const auto text = std::format(L"O:{0}G:{0}D:P(A;;FRFX;;;{0})", sid);
            done = ConvertStringSecurityDescriptorToSecurityDescriptorW(text.c_str(), SDDL_REVISION_1, &security_,
                                                                        &security_size_);
            LocalFree(sid);
        }
        if (!done) throw Error(std::format("disk permissions: {}", std::system_category().message(GetLastError())));
    }

    static WinFspMount& self(FSP_FILE_SYSTEM* disk) { return *static_cast<WinFspMount*>(disk->UserContext); }

    // No exception may reach WinFsp, written in C. Only names can throw here.
    template <class Work>
    static NTSTATUS guard(Work work) noexcept {
        try {
            return work();
        } catch (const std::bad_alloc&) {
            return STATUS_INSUFFICIENT_RESOURCES;
        } catch (const std::exception&) {
            return STATUS_OBJECT_NAME_INVALID;
        }
    }

    // Windows tells a missing file from a missing parent folder.
    NTSTATUS missing(TgPath path, Errc error) {
        if (error == Errc::not_found && !path.names.empty()) {
            path.names.pop_back();
            const auto parent = core_.stat(path);
            if (!parent || !parent->directory) return STATUS_OBJECT_PATH_NOT_FOUND;
        }
        return to_status(error);
    }

    NTSTATUS copy_security(PSECURITY_DESCRIPTOR out, SIZE_T* size) const {
        const auto available = *size;
        *size = security_size_;
        if (available < security_size_) return STATUS_BUFFER_OVERFLOW;
        if (out) std::memcpy(out, security_, security_size_);
        return STATUS_SUCCESS;
    }

    static NTSTATUS get_volume_info(FSP_FILE_SYSTEM* disk, FSP_FSCTL_VOLUME_INFO* info) {
        const auto& label = self(disk).label_;
        const auto stored = self(disk).core_.stored();
        if (!stored) return to_status(stored.error());
        const std::uint64_t size = self(disk).size_;
        info->TotalSize = size;
        info->FreeSize = size - std::min(*stored, size);
        info->VolumeLabelLength = static_cast<UINT16>(label.size() * sizeof(WCHAR));
        std::ranges::copy(label, info->VolumeLabel);
        return STATUS_SUCCESS;
    }

    static NTSTATUS get_security_by_name(FSP_FILE_SYSTEM* disk, PWSTR name, PUINT32 attributes,
                                         PSECURITY_DESCRIPTOR security, SIZE_T* size) {
        return guard([&] {
            const auto path = to_path(name);
            const auto entry = self(disk).core_.stat(path);
            if (!entry) return self(disk).missing(path, entry.error());
            FSP_FSCTL_FILE_INFO info;
            describe(*entry, info);
            if (attributes) *attributes = info.FileAttributes;
            return size ? self(disk).copy_security(security, size) : STATUS_SUCCESS;
        });
    }

    static NTSTATUS open(FSP_FILE_SYSTEM* disk, PWSTR name, UINT32, UINT32, PVOID* context, FSP_FSCTL_FILE_INFO* info) {
        return guard([&] {
            auto& core = self(disk).core_;
            auto path = to_path(name);
            const auto entry = core.stat(path);
            if (!entry) return self(disk).missing(path, entry.error());
            auto node = std::make_unique<Node>(Node{std::move(path), *entry});
            if (!entry->directory) {
                const auto handle = core.open(node->path, OpenMode::read);
                if (!handle) return to_status(handle.error());
                node->handle = *handle;
            }
            describe(node->entry, *info);
            *context = node.release();
            return STATUS_SUCCESS;
        });
    }

    static VOID close(FSP_FILE_SYSTEM* disk, PVOID context) {
        const std::unique_ptr<Node> node(static_cast<Node*>(context));
        if (!node->entry.directory) self(disk).core_.close(node->handle);
        FspFileSystemDeleteDirectoryBuffer(&node->listing);
    }

    static NTSTATUS read(FSP_FILE_SYSTEM* disk, PVOID context, PVOID buffer, UINT64 offset, ULONG length, PULONG read) {
        const auto& node = *static_cast<Node*>(context);
        const auto count = self(disk).core_.read(node.handle, offset, {static_cast<std::byte*>(buffer), length});
        if (!count) return to_status(count.error());
        *read = static_cast<ULONG>(*count);
        return *count == 0 && length > 0 ? STATUS_END_OF_FILE : STATUS_SUCCESS;
    }

    static NTSTATUS get_file_info(FSP_FILE_SYSTEM*, PVOID context, FSP_FSCTL_FILE_INFO* info) {
        describe(static_cast<Node*>(context)->entry, *info);
        return STATUS_SUCCESS;
    }

    static NTSTATUS get_security(FSP_FILE_SYSTEM* disk, PVOID, PSECURITY_DESCRIPTOR security, SIZE_T* size) {
        return self(disk).copy_security(security, size);
    }

    static NTSTATUS read_directory(FSP_FILE_SYSTEM* disk, PVOID context, PWSTR, PWSTR marker, PVOID buffer, ULONG length,
                                   PULONG read) {
        auto& node = *static_cast<Node*>(context);
        NTSTATUS status = STATUS_SUCCESS;
        if (FspFileSystemAcquireDirectoryBuffer(&node.listing, marker == nullptr, &status)) {
            status = guard([&] { return self(disk).fill(node); });
            FspFileSystemReleaseDirectoryBuffer(&node.listing);
        }
        if (!NT_SUCCESS(status)) return status;
        FspFileSystemReadDirectoryBuffer(&node.listing, marker, buffer, length, read);
        return STATUS_SUCCESS;
    }

    NTSTATUS fill(Node& node) {
        const auto entries = core_.list(node.path);
        if (!entries) return to_status(entries.error());
        NTSTATUS status = STATUS_SUCCESS;
        const auto add = [&](const std::wstring& name, const Entry& entry) {
            alignas(FSP_FSCTL_DIR_INFO) std::byte space[sizeof(FSP_FSCTL_DIR_INFO) + 255 * sizeof(WCHAR)]{};
            auto& line = *reinterpret_cast<FSP_FSCTL_DIR_INFO*>(space);
            const auto bytes = std::min<std::size_t>(name.size(), 255) * sizeof(WCHAR);
            line.Size = static_cast<UINT16>(sizeof(FSP_FSCTL_DIR_INFO) + bytes);
            describe(entry, line.FileInfo);
            std::memcpy(line.FileNameBuf, name.data(), bytes);
            return FspFileSystemFillDirectoryBuffer(&node.listing, &line, &status) != 0;
        };
        if (!node.path.names.empty() && (!add(L".", node.entry) || !add(L"..", node.entry))) return status;
        for (const auto& entry : *entries)
            if (!add(std::filesystem::path(entry.name).wstring(), entry)) return status;
        return STATUS_SUCCESS;
    }

    FileSystemCore& core_;
    std::wstring label_;
    std::atomic<std::uint64_t> size_;
    FSP_FILE_SYSTEM* disk_ = nullptr;
    PSECURITY_DESCRIPTOR security_ = nullptr;
    ULONG security_size_ = 0;
};

}  // namespace

std::unique_ptr<Mount> mount_disk(FileSystemCore& core, const std::string& point, const std::string& label, std::uint64_t size) {
    return std::make_unique<WinFspMount>(core, point, label, size);
}

}  // namespace tgdisk
