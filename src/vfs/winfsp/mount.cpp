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
    Entry entry;              // as of the opening
    Handle handle = 0;        // files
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
        case Errc::exists: return STATUS_OBJECT_NAME_COLLISION;
        case Errc::not_empty: return STATUS_DIRECTORY_NOT_EMPTY;
        case Errc::no_space: return STATUS_DISK_FULL;
        case Errc::not_supported: return STATUS_NOT_SUPPORTED;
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
        : core_(core), label_(std::filesystem::path(label).wstring()) {
        core_.set_capacity(size);
        label_.resize(std::min(label_.size(), std::size(FSP_FSCTL_VOLUME_INFO{}.VolumeLabel)));
        if (!NT_SUCCESS(FspLoad(nullptr)))
            throw Error("WinFsp is not installed: https://github.com/winfsp/winfsp/releases/latest");
        // Windows answers "access denied" for the letter of a real drive: better to say why.
        const bool letter = point.size() == 2 && point[1] == ':';
        if (letter && letter_in_use(point[0])) already_used(point);
        build_security(L"FRFX", readable_);
        build_security(L"FA", writable_);

        FSP_FSCTL_VOLUME_PARAMS params{};
        params.SectorSize = allocation_unit;
        params.SectorsPerAllocationUnit = 1;
        params.MaxComponentLength = 255;
        // Windows must not keep the size of a file: with an old one, a program that adds to the file writes over its end.
        params.FileInfoTimeout = 0;
        params.CasePreservedNames = 1;
        params.UnicodeOnDisk = 1;
        params.PostCleanupWhenModifiedOnly = 1;
        params.FlushAndPurgeOnCleanup = 1;
        params.UmFileContextIsUserContext2 = 1;
        wcscpy_s(params.FileSystemName, L"tgdisk");

        static const auto operations = [] {
            FSP_FILE_SYSTEM_INTERFACE table{};
            table.GetVolumeInfo = get_volume_info;
            table.GetSecurityByName = get_security_by_name;
            table.Create = create;
            table.Overwrite = overwrite;
            table.Write = write;
            table.Flush = flush;
            table.SetBasicInfo = set_basic_info;
            table.SetFileSize = set_file_size;
            table.CanDelete = can_delete;
            table.Rename = rename;
            table.Cleanup = cleanup;
            // Without it, Windows reports a successful permission change.
            table.SetSecurity = [](FSP_FILE_SYSTEM* disk, PVOID, SECURITY_INFORMATION, PSECURITY_DESCRIPTOR) -> NTSTATUS {
                return self(disk).core_.writable() ? STATUS_INVALID_DEVICE_REQUEST : STATUS_MEDIA_WRITE_PROTECTED;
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

    void resize(std::uint64_t size) override { core_.set_capacity(size); }

private:
    void release() {
        if (disk_) FspFileSystemDelete(disk_);
        LocalFree(readable_.descriptor);
        LocalFree(writable_.descriptor);
    }

    void check(NTSTATUS status, const std::string& what) {
        if (NT_SUCCESS(status)) return;
        release();
        throw Error(std::format("{}: {}", what, message(status)));
    }

    struct Security {
        PSECURITY_DESCRIPTOR descriptor = nullptr;
        ULONG size = 0;
    };

    // `rights` for the user of the session, nothing for the others.
    void build_security(const wchar_t* rights, Security& security) {
        alignas(TOKEN_USER) std::byte user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
        DWORD size = 0;
        PWSTR sid = nullptr;
        bool done = GetTokenInformation(GetCurrentProcessToken(), TokenUser, user, sizeof(user), &size) &&
                    ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(user)->User.Sid, &sid);
        if (done) {
            const auto text = std::format(L"O:{0}G:{0}D:P(A;;{1};;;{0})", sid, rights);
            done = ConvertStringSecurityDescriptorToSecurityDescriptorW(text.c_str(), SDDL_REVISION_1,
                                                                        &security.descriptor, &security.size);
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
        const auto& security = core_.writable() ? writable_ : readable_;
        const auto available = *size;
        *size = security.size;
        if (available < security.size) return STATUS_BUFFER_OVERFLOW;
        if (out) std::memcpy(out, security.descriptor, security.size);
        return STATUS_SUCCESS;
    }

    static NTSTATUS get_volume_info(FSP_FILE_SYSTEM* disk, FSP_FSCTL_VOLUME_INFO* info) {
        const auto& label = self(disk).label_;
        const auto stored = self(disk).core_.stored();
        if (!stored) return to_status(stored.error());
        const std::uint64_t size = self(disk).core_.capacity();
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

    // Tells Windows the real case of the name. Without it, programs see it in capitals, and changing only the case of a name
    // does nothing.
    void give_name(std::int64_t ino, FSP_FSCTL_FILE_INFO* info) {
        const auto path = core_.path(ino);
        if (!path) return;
        const auto name = std::filesystem::path(path->str()).make_preferred().wstring();
        auto& opened = *FspFileSystemGetOpenFileInfo(info);
        if (name.size() * sizeof(WCHAR) > opened.NormalizedNameSize) return;
        std::ranges::copy(name, opened.NormalizedName);
        opened.NormalizedNameSize = static_cast<UINT16>(name.size() * sizeof(WCHAR));
    }

    static NTSTATUS open(FSP_FILE_SYSTEM* disk, PWSTR name, UINT32, UINT32 access, PVOID* context, FSP_FSCTL_FILE_INFO* info) {
        return guard([&] {
            auto& core = self(disk).core_;
            const auto path = to_path(name);
            const auto entry = core.stat(path);
            if (!entry) return self(disk).missing(path, entry.error());
            auto node = std::make_unique<Node>(Node{*entry});
            if (!entry->directory) {
                const bool write = (access & (FILE_WRITE_DATA | FILE_APPEND_DATA)) != 0;
                const bool contents = (access & (FILE_READ_DATA | FILE_EXECUTE)) != 0;
                const auto handle = core.open(path, write ? OpenMode::write : OpenMode::read, contents);
                if (!handle) return to_status(handle.error());
                node->handle = *handle;
            }
            describe(node->entry, *info);
            self(disk).give_name(node->entry.ino, info);
            *context = node.release();
            return STATUS_SUCCESS;
        });
    }

    // The attributes and permissions requested are ignored: tgdisk does not keep any.
    static NTSTATUS create(FSP_FILE_SYSTEM* disk, PWSTR name, UINT32 options, UINT32, UINT32, PSECURITY_DESCRIPTOR, UINT64,
                           PVOID* context, FSP_FSCTL_FILE_INFO* info) {
        return guard([&] {
            auto& core = self(disk).core_;
            const auto path = to_path(name);
            Handle handle = 0;
            if (options & FILE_DIRECTORY_FILE) {
                if (const auto error = core.make_folder(path)) return self(disk).missing(path, *error);
            } else {
                const auto created = core.create(path, (options & FILE_DELETE_ON_CLOSE) != 0);
                if (!created) return self(disk).missing(path, created.error());
                handle = *created;
            }
            const auto entry = core.stat(path);
            if (!entry) {
                core.close(handle);
                return to_status(entry.error());
            }
            auto node = std::make_unique<Node>(Node{*entry, handle});
            describe(node->entry, *info);
            self(disk).give_name(node->entry.ino, info);
            *context = node.release();
            return STATUS_SUCCESS;
        });
    }

    // Answers with the current state of the file, as Windows expects after each change.
    NTSTATUS refresh(const Node& node, FSP_FSCTL_FILE_INFO* info) {
        const auto ino = node.entry.directory ? Result(node.entry.ino) : core_.inode(node.handle);
        const auto entry = ino ? core_.stat(*ino) : Result<Entry>(ino.error());
        describe(entry ? *entry : node.entry, *info);  // once deleted, a file keeps its last known state
        return STATUS_SUCCESS;
    }

    NTSTATUS answer(Status error, PVOID context, FSP_FSCTL_FILE_INFO* info) {
        return error ? to_status(*error) : refresh(*static_cast<Node*>(context), info);
    }

    static NTSTATUS overwrite(FSP_FILE_SYSTEM* disk, PVOID context, UINT32, BOOLEAN, UINT64, FSP_FSCTL_FILE_INFO* info) {
        auto& core = self(disk).core_;
        const auto handle = static_cast<Node*>(context)->handle;
        // Windows also empties a file for a program that only asked to read it.
        if (const auto error = core.make_writable(handle)) return to_status(*error);
        return self(disk).answer(core.resize(handle, 0), context, info);
    }

    static NTSTATUS set_file_size(FSP_FILE_SYSTEM* disk, PVOID context, UINT64 size, BOOLEAN allocation, FSP_FSCTL_FILE_INFO* info) {
        auto& core = self(disk).core_;
        const auto handle = static_cast<Node*>(context)->handle;
        if (allocation) {
            // Nothing is reserved ahead, but a smaller allocation cuts the file.
            const auto ino = core.inode(handle);
            const auto entry = ino ? core.stat(*ino) : Result<Entry>(ino.error());
            if (!entry) return to_status(entry.error());
            if (size >= entry->size) return self(disk).refresh(*static_cast<Node*>(context), info);
        }
        return self(disk).answer(core.resize(handle, size), context, info);
    }

    static NTSTATUS write(FSP_FILE_SYSTEM* disk, PVOID context, PVOID buffer, UINT64 offset, ULONG length, BOOLEAN at_end,
                          BOOLEAN constrained, PULONG written, FSP_FSCTL_FILE_INFO* info) {
        const auto count = self(disk).core_.write(static_cast<Node*>(context)->handle, at_end ? std::nullopt : std::optional(offset),
                                                  {static_cast<const std::byte*>(buffer), length}, !constrained);
        if (!count) return to_status(count.error());
        *written = static_cast<ULONG>(*count);
        return self(disk).refresh(*static_cast<Node*>(context), info);
    }

    // No context: the whole disk, whose closed files are already safe.
    static NTSTATUS flush(FSP_FILE_SYSTEM* disk, PVOID context, FSP_FSCTL_FILE_INFO* info) {
        if (!context) return STATUS_SUCCESS;
        const auto& node = *static_cast<Node*>(context);
        return self(disk).answer(node.entry.directory ? Status() : self(disk).core_.sync(node.handle), context, info);
    }

    // Only the modification date is kept. A refusal would stop the copy of a hidden or read-only file.
    static NTSTATUS set_basic_info(FSP_FILE_SYSTEM* disk, PVOID context, UINT32, UINT64, UINT64, UINT64 mtime, UINT64,
                                   FSP_FSCTL_FILE_INFO* info) {
        auto& core = self(disk).core_;
        const auto& node = *static_cast<Node*>(context);
        if (!core.writable()) return STATUS_MEDIA_WRITE_PROTECTED;
        if (mtime == 0) return self(disk).refresh(node, info);
        const auto ino = node.entry.directory ? Result(node.entry.ino) : core.inode(node.handle);
        const auto time = from_filetime(static_cast<std::int64_t>(mtime));
        return self(disk).answer(ino ? core.set_mtime(*ino, time, node.handle) : Status(ino.error()), context, info);
    }

    static NTSTATUS can_delete(FSP_FILE_SYSTEM* disk, PVOID, PWSTR name) {
        return guard([&] {
            const auto error = self(disk).core_.can_remove(to_path(name));
            return error ? to_status(*error) : STATUS_SUCCESS;
        });
    }

    static NTSTATUS rename(FSP_FILE_SYSTEM* disk, PVOID, PWSTR from, PWSTR to, BOOLEAN replace) {
        return guard([&] {
            const auto target = to_path(to);
            if (const auto error = self(disk).core_.rename(to_path(from), target, replace)) {
                // As on any Windows disk, a folder is never replaced.
                if (*error == Errc::exists && replace) return STATUS_ACCESS_DENIED;
                return self(disk).missing(target, *error);
            }
            return STATUS_SUCCESS;
        });
    }

    static VOID cleanup(FSP_FILE_SYSTEM* disk, PVOID, PWSTR name, ULONG flags) {
        if (!(flags & FspCleanupDelete)) return;
        // Windows has no way to hear about a failure here. The core logs it, and the file stays.
        guard([&] {
            self(disk).core_.remove(to_path(name));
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

    static NTSTATUS get_file_info(FSP_FILE_SYSTEM* disk, PVOID context, FSP_FSCTL_FILE_INFO* info) {
        return self(disk).refresh(*static_cast<Node*>(context), info);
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
        // Found by its identifier: the folder, or one above it, may have been renamed since it was opened.
        const auto path = core_.path(node.entry.ino);
        if (!path) return to_status(path.error());
        const auto entries = core_.list(*path);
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
        if (!path->names.empty() && (!add(L".", node.entry) || !add(L"..", node.entry))) return status;
        for (const auto& entry : *entries)
            if (!add(std::filesystem::path(entry.name).wstring(), entry)) return status;
        return STATUS_SUCCESS;
    }

    FileSystemCore& core_;
    std::wstring label_;
    FSP_FILE_SYSTEM* disk_ = nullptr;
    Security readable_;
    Security writable_;
};

}  // namespace

std::unique_ptr<Mount> mount_disk(FileSystemCore& core, const std::string& point, const std::string& label, std::uint64_t size) {
    return std::make_unique<WinFspMount>(core, point, label, size);
}

}  // namespace tgdisk
