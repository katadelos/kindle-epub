#include "reader/book.hpp"
#include "reader/css.hpp"

#include <algorithm>
#include <malloc.h>
#include <iomanip>
#include <limits>
#include <sstream>
#include <utility>

#include "epub/error.hpp"
#include "epub/path.hpp"

namespace kindle_epub {
namespace reader {
namespace {

const std::uint64_t kBytesPerUserLocation = 150;
const std::size_t kMaxCachedResourceBytes = 1024 * 1024;
const std::size_t kMaxResourceCacheBytes = 2 * 1024 * 1024;
const std::size_t kMaxLoadedDocumentBytes = 8 * 1024 * 1024;

class ResourceCacheLock {
public:
    explicit ResourceCacheLock(pthread_mutex_t& mutex) : mutex_(mutex) {
        pthread_mutex_lock(&mutex_);
    }
    ~ResourceCacheLock() {
        pthread_mutex_unlock(&mutex_);
    }
    ResourceCacheLock(const ResourceCacheLock&) = delete;
    ResourceCacheLock& operator=(const ResourceCacheLock&) = delete;

private:
    pthread_mutex_t& mutex_;
};

std::string stripQuery(const std::string& value) {
    const std::size_t query = value.find('?');
    return query == std::string::npos ? value : value.substr(0, query);
}

std::string mimeSuffix(const std::string& mediaType) {
    return mediaType.empty() ? std::string() : "?mime=" + mediaType;
}

} // namespace

Book::Book(const std::shared_ptr<epub::Archive>& archive, const epub::Package& package)
    : archive_(archive), package_(package) {
    pthread_mutex_init(&resourceCacheMutex_, nullptr);
    pthread_mutex_init(&documentMutex_, nullptr);
}

Book::~Book() {
    pthread_mutex_destroy(&documentMutex_);
    pthread_mutex_destroy(&resourceCacheMutex_);
}

std::shared_ptr<Book> Book::open(const std::string& filename, const epub::ArchiveLimits& limits) {
    const std::shared_ptr<epub::Archive> archive = epub::Archive::open(filename, limits);
    const epub::Package package = epub::Package::parse(*archive);
    std::shared_ptr<Book> book(new Book(archive, package));
    book->buildResourceIndex();
    book->buildDocuments();
    malloc_trim(0);
    return book;
}

void Book::releaseContent() {
    {
        ResourceCacheLock lock(documentMutex_);
        std::vector<LoadedCacheEntry>().swap(loadedDocuments_);
        loadedBytes_ = 0;
        loadedTick_ = 0;
        std::vector<ContentDocument>().swap(documents_);
        documentIndexByPath_.clear();
        linksByUri_.clear();
        linkUriByTarget_.clear();
    }
    ResourceCacheLock lock(resourceCacheMutex_);
    resourceCache_.clear();
    resourceCacheBytes_ = 0;
    malloc_trim(0);
}

void Book::buildResourceIndex() {
    std::uint32_t index = 1;
    for (const auto& entry : package_.manifest()) {
        const epub::ManifestItem& item = entry.second;
        if (index > std::numeric_limits<std::uint16_t>::max()) {
            throw epub::Error(epub::ErrorCode::LimitExceeded,
                              "EPUB has too many manifest resources for Kindle IDs");
        }
        std::ostringstream identifier;
        identifier << (item.mediaType == "text/css" ? "kindle:flow:" : "kindle:embed:")
                   << std::uppercase << std::hex << std::setw(4) << std::setfill('0') << index++;
        ResourceRecord record;
        record.id = identifier.str();
        record.path = item.path;
        record.mediaType = item.mediaType;
        resourcesById_.insert(std::make_pair(record.id, record));
        resourceIdByPath_.insert(std::make_pair(record.path, record.id));
    }
}

std::string Book::resourceIdForPath(const std::string& path) const {
    if (path.empty()) {
        return {};
    }
    const auto found = resourceIdByPath_.find(epub::canonicalArchivePath(path));
    return found == resourceIdByPath_.end() ? std::string() : found->second;
}

std::string Book::resourceUri(const std::string& path) const {
    const std::string identifier = resourceIdForPath(path);
    if (identifier.empty()) {
        return {};
    }
    return identifier + mimeSuffix(resourcesById_.at(identifier).mediaType);
}

std::string Book::linkUri(const std::string& path, const std::string& fragment) const {
    const LinkTarget target{epub::canonicalArchivePath(path), fragment};
    const std::pair<std::string, std::string> key(target.path, target.fragment);
    const auto existing = linkUriByTarget_.find(key);
    if (existing != linkUriByTarget_.end()) {
        return existing->second;
    }
    const std::string uri = "kindle:epub-link:" + std::to_string(linksByUri_.size() + 1);
    linksByUri_.emplace(uri, target);
    linkUriByTarget_.emplace(key, uri);
    return uri;
}

void Book::buildDocuments() {
    documents_.reserve(package_.spine().size());
    loadedDocuments_.reserve(package_.spine().size());
    std::uint64_t cursor = 0;
    std::uint64_t nextAid = 0;
    for (const auto& spine : package_.spine()) {
        const std::uint64_t aidStart = nextAid;
        ParsedContentDocument parsed = parseContentDocument(
            spine.path,
            archive_->readText(spine.path),
            static_cast<std::uint32_t>(documents_.size()),
            nextAid,
            [this](const std::string& path, const std::string& fragment) {
                return linkUri(path, fragment);
            },
            [this](const std::string& path) { return resourceUri(path); },
            false);
        ContentDocument document = std::move(parsed.document);
        const std::shared_ptr<LoadedDocument>& content = parsed.content;
        document.aidStart = aidStart;
        const std::size_t insertion = content->fragmentInsertionOffset;
        if (insertion > content->skeleton.size()) {
            throw epub::Error(epub::ErrorCode::InvalidDocument,
                              "EPUB fragment insertion point is outside its skeleton");
        }
        const std::uint64_t remaining = std::numeric_limits<std::uint64_t>::max() - cursor;
        if (content->skeleton.size() > remaining ||
            content->fragment.size() > remaining - content->skeleton.size()) {
            throw epub::Error(epub::ErrorCode::LimitExceeded,
                              "EPUB content position space overflowed");
        }
        const std::size_t skeletonSize = content->skeleton.size();
        const std::size_t fragmentSize = content->fragment.size();
        document.startPosition = cursor + insertion;
        document.endPosition = document.startPosition + fragmentSize;
        for (auto& anchor : document.anchorOffsets) {
            anchor.second += document.startPosition;
        }
        // Keep only the lightweight position/anchor metadata. Chapter payloads
        // are rebuilt on demand and held in the bounded loaded-document cache.
        documentIndexByPath_.insert(std::make_pair(document.path, documents_.size()));
        cursor += skeletonSize;
        cursor += fragmentSize;
        documents_.push_back(std::move(document));
        loadedDocuments_.push_back(LoadedCacheEntry());
    }
    if (documents_.empty()) {
        throw epub::Error(epub::ErrorCode::MissingSpine,
                          "EPUB contains no renderable spine documents");
    }
    size_ = cursor;
}

std::shared_ptr<const LoadedDocument> Book::loadDocument(std::size_t index) const {
    ResourceCacheLock lock(documentMutex_);
    if (index >= documents_.size()) {
        throw epub::Error(epub::ErrorCode::InvalidDocument,
                          "EPUB spine document index is out of range");
    }
    LoadedCacheEntry& entry = loadedDocuments_[index];
    if (entry.payload) {
        entry.lastUse = ++loadedTick_;
        return entry.payload;
    }
    const ContentDocument& document = documents_[index];
    std::uint64_t nextAid = document.aidStart;
    ParsedContentDocument parsed = parseContentDocument(
        document.path,
        archive_->readText(document.path),
        document.index,
        nextAid,
        [this](const std::string& path, const std::string& fragment) {
            return linkUri(path, fragment);
        },
        [this](const std::string& path) { return resourceUri(path); },
        true);
    std::shared_ptr<const LoadedDocument> payload = std::move(parsed.content);
    entry.payload = payload;
    entry.lastUse = ++loadedTick_;
    entry.bytes = payload->memoryUsage();
    loadedBytes_ += entry.bytes;
    evictLoadedDocuments(index);
    return payload;
}

void Book::evictLoadedDocuments(std::size_t keepIndex) const {
    while (loadedBytes_ > kMaxLoadedDocumentBytes) {
        std::size_t victim = loadedDocuments_.size();
        std::uint64_t oldest = std::numeric_limits<std::uint64_t>::max();
        for (std::size_t i = 0; i < loadedDocuments_.size(); ++i) {
            if (i == keepIndex || !loadedDocuments_[i].payload) {
                continue;
            }
            if (loadedDocuments_[i].lastUse < oldest) {
                oldest = loadedDocuments_[i].lastUse;
                victim = i;
            }
        }
        if (victim == loadedDocuments_.size()) {
            break;
        }
        loadedBytes_ -= loadedDocuments_[victim].bytes;
        loadedDocuments_[victim] = LoadedCacheEntry();
    }
}

const ContentDocument& Book::documentForPosition(std::uint64_t position) const {
    if (position >= size_) {
        throw epub::Error(epub::ErrorCode::InvalidDocument,
                          "book position is outside EPUB content");
    }

    // The Kindle position space includes the skeleton bytes surrounding each
    // fragment. Stock Mobi8 maps a position at a fragment end, or in the gap
    // before the following fragment, forward to that following fragment.
    // Searching by start position maps those gaps backward and can leave KRF
    // asking for a fragment at its exact end indefinitely.
    const auto found = std::upper_bound(documents_.begin(),
                                        documents_.end(),
                                        position,
                                        [](std::uint64_t value, const ContentDocument& document) {
                                            return value < document.endPosition;
                                        });
    // The final skeleton suffix belongs to the last fragment.
    return found == documents_.end() ? documents_.back() : *found;
}

const ContentDocument& Book::documentByPath(const std::string& path) const {
    const std::string canonical = epub::canonicalArchivePath(path);
    const std::map<std::string, std::size_t>::const_iterator found =
        documentIndexByPath_.find(canonical);
    if (found == documentIndexByPath_.end()) {
        throw epub::Error(epub::ErrorCode::InvalidDocument,
                          "path is not present in the EPUB spine: " + canonical);
    }
    return documents_[found->second];
}

void Book::cacheResource(
    const std::string& id,
    const std::shared_ptr<const std::vector<unsigned char>>& bytes) const {
    const std::size_t size = bytes ? bytes->size() : 0;
    if (size > kMaxResourceCacheBytes) {
        return;
    }
    ResourceCacheLock lock(resourceCacheMutex_);
    const auto existing = resourceCache_.find(id);
    if (existing != resourceCache_.end()) {
        resourceCacheBytes_ -= existing->second.bytes ? existing->second.bytes->size() : 0;
        existing->second.bytes = bytes;
        existing->second.lastUse = ++resourceCacheTick_;
    } else {
        ResourceCacheEntry entry;
        entry.bytes = bytes;
        entry.lastUse = ++resourceCacheTick_;
        resourceCache_.insert(std::make_pair(id, entry));
    }
    resourceCacheBytes_ += size;
    while (resourceCacheBytes_ > kMaxResourceCacheBytes && !resourceCache_.empty()) {
        auto oldest = resourceCache_.begin();
        for (auto entry = resourceCache_.begin(); entry != resourceCache_.end(); ++entry) {
            if (entry->second.lastUse < oldest->second.lastUse) {
                oldest = entry;
            }
        }
        resourceCacheBytes_ -= oldest->second.bytes ? oldest->second.bytes->size() : 0;
        resourceCache_.erase(oldest);
    }
}

ResourceData Book::readResource(const std::string& idOrUri) const {
    const std::string identifier = stripQuery(idOrUri);
    const auto found = resourcesById_.find(identifier);
    if (found == resourcesById_.end()) {
        throw epub::Error(epub::ErrorCode::MissingResource,
                          "unknown EPUB resource identifier: " + idOrUri);
    }
    ResourceData result;
    result.id = found->second.id;
    result.path = found->second.path;
    result.mediaType = found->second.mediaType;
    std::shared_ptr<const std::vector<unsigned char>> bytes;
    {
        ResourceCacheLock lock(resourceCacheMutex_);
        const auto cached = resourceCache_.find(identifier);
        if (cached != resourceCache_.end()) {
            cached->second.lastUse = ++resourceCacheTick_;
            bytes = cached->second.bytes;
        }
    }
    if (!bytes) {
        std::vector<unsigned char> content = archive_->read(result.path);
        if (result.mediaType == "text/css") {
            const std::string source(content.begin(), content.end());
            const std::string rewritten = rewritePaginationCss(rewriteCssUrls(
                source, result.path, [this](const std::string& path) { return resourceUri(path); }));
            content.assign(rewritten.begin(), rewritten.end());
        }
        bytes = std::make_shared<std::vector<unsigned char>>(std::move(content));
        if (result.mediaType == "text/css" || bytes->size() <= kMaxCachedResourceBytes) {
            cacheResource(identifier, bytes);
        }
    }
    result.bytes = bytes;
    return result;
}

std::uint64_t Book::positionForLink(const std::string& uri) const {
    const auto found = linksByUri_.find(uri);
    if (found == linksByUri_.end()) {
        throw epub::Error(epub::ErrorCode::InvalidDocument, "unknown EPUB link: " + uri);
    }
    return positionForPath(found->second.path, found->second.fragment);
}

std::uint64_t Book::positionForPath(const std::string& path, const std::string& fragment) const {
    const ContentDocument& document = documentByPath(path);
    if (fragment.empty()) {
        return document.startPosition;
    }
    const std::map<std::string, std::uint64_t>::const_iterator anchor =
        document.anchorOffsets.find(fragment);
    if (anchor == document.anchorOffsets.end()) {
        throw epub::Error(epub::ErrorCode::InvalidDocument,
                          "EPUB link target does not exist: " + path + "#" + fragment);
    }
    return anchor->second;
}

std::uint64_t Book::userLocationForPosition(std::uint64_t position) const {
    if (position > size_) {
        position = size_;
    }
    return position / kBytesPerUserLocation;
}

std::uint64_t Book::positionForUserLocation(std::uint64_t location) const {
    if (location > std::numeric_limits<std::uint64_t>::max() / kBytesPerUserLocation) {
        return size_;
    }
    return std::min(size_, location * kBytesPerUserLocation);
}

} // namespace reader

} // namespace kindle_epub
