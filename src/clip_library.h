#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct ClipItem {
    std::wstring filePath;
    std::wstring fileName;
    std::wstring displayDate;
    std::wstring shareUrl;
    uint64_t fileSizeBytes = 0;
    uint64_t writeTime64 = 0;
    double durationSeconds = 0.0;
    uint32_t width = 0;
    uint32_t height = 0;
    bool isFavorite = false;
    std::wstring favCategory;
};

struct FavCategoryData {
    std::vector<std::wstring> categories;
    std::unordered_map<std::wstring, std::wstring> clipToCategory;
};

std::wstring GetFavoritesFilePath();
std::unordered_set<std::wstring> LoadFavorites(const std::wstring& favPath);
bool SetClipFavorite(const std::wstring& favPath, const std::wstring& fileName, bool favorite);
void UpdateFavoriteOnRename(const std::wstring& favPath, const std::wstring& oldFileName, const std::wstring& newFileName);

std::wstring GetFavCategoriesFilePath();
FavCategoryData LoadFavCategories(const std::wstring& catPath);
bool SaveFavCategories(const std::wstring& catPath, const FavCategoryData& data);
bool AddFavCategory(const std::wstring& catPath, const std::wstring& rawName, std::wstring* outCanonicalName = nullptr);
bool RenameFavCategory(const std::wstring& catPath, const std::wstring& oldName, const std::wstring& rawNewName, std::wstring* outCanonicalNewName = nullptr);
bool DeleteFavCategory(const std::wstring& catPath, const std::wstring& categoryName);
bool SetClipFavCategory(const std::wstring& catPath, const std::wstring& fileName, const std::wstring& categoryName);
void UpdateFavCategoryOnRename(const std::wstring& catPath, const std::wstring& oldFileName, const std::wstring& newFileName);

std::wstring GetClipLinksFilePath();
// https:// link on a known upload host, safe to open or copy.
bool IsSafeShareUrl(const std::wstring& url);
std::unordered_map<std::wstring, std::wstring> LoadClipLinks(const std::wstring& linksPath);
bool SetClipShareLink(const std::wstring& linksPath, const std::wstring& fileName, const std::wstring& url);
void UpdateClipLinkOnRename(const std::wstring& linksPath, const std::wstring& oldFileName, const std::wstring& newFileName);

std::vector<ClipItem> ScanClipsFolder(const std::wstring& dir, const std::wstring& favPath = L"");
// Yalnızca sayar (ScanClipsFolder ile aynı süzgeçler); metadata okumaz.
size_t CountClips(const std::wstring& dir);
void ClearClipMetadataCache();
void InvalidateClipMetadata(const std::wstring& path);
HBITMAP DecodeClipThumbnail(const std::wstring& filePath, int targetW, int targetH,
                            double* outDurationSec = nullptr, uint32_t* outW = nullptr, uint32_t* outH = nullptr);
bool TrashClipFile(const std::wstring& filePath);
bool RenameClipFile(const std::wstring& oldPath, const std::wstring& newName, std::wstring& outNewPath);
