#pragma once

#include <filesystem>

#include <windows.h>

#include <aclapi.h>

// True if the current user is the only one who has rights on this file or folder.
inline bool only_for_user(const std::filesystem::path& file) {
    alignas(TOKEN_USER) std::byte user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
    DWORD size = 0;
    PACL acl = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!GetTokenInformation(GetCurrentProcessToken(), TokenUser, user, sizeof(user), &size) ||
        GetNamedSecurityInfoW(file.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &acl, nullptr,
                              &descriptor) != ERROR_SUCCESS)
        return false;
    bool only = acl && acl->AceCount > 0;  // no list: everyone has all rights
    for (DWORD i = 0; only && i < acl->AceCount; ++i) {
        ACCESS_ALLOWED_ACE* ace = nullptr;
        only = GetAce(acl, i, reinterpret_cast<void**>(&ace)) &&
               EqualSid(&ace->SidStart, reinterpret_cast<TOKEN_USER*>(user)->User.Sid);
    }
    LocalFree(descriptor);
    return only;
}
