#ifndef KINDLE_EPUB_DOCUMENT_HPP
#define KINDLE_EPUB_DOCUMENT_HPP

#include "reader/links.hpp"
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace kindle_epub {
namespace reader {

struct Word {
    std::string text;
    std::uint64_t position = 0;
    std::uint64_t endPosition = 0;
    bool leadingSpace = false;
};

// Compact word record: offsets are byte positions in the serialized fragment.
// The high bit of start stores whether whitespace preceded the word, keeping
// the record at 8 bytes. Word text is decoded on demand so large books do not
// retain millions of separately allocated strings.
struct WordIndex {
    static constexpr std::uint32_t kLeadingSpace = 0x80000000U;
    static constexpr std::uint32_t kMaxOffset = 0x7fffffffU;

    static WordIndex make(std::uint32_t start, std::uint32_t end, bool leadingSpace) {
        WordIndex indexed;
        indexed.start = start | (leadingSpace ? kLeadingSpace : 0U);
        indexed.end = end;
        return indexed;
    }

    std::uint32_t startOffset() const {
        return start & kMaxOffset;
    }
    std::uint32_t endOffset() const {
        return end;
    }
    bool leadingSpace() const {
        return (start & kLeadingSpace) != 0U;
    }

    std::uint32_t start = 0;
    std::uint32_t end = 0;
};
static_assert(sizeof(WordIndex) == 8, "WordIndex must remain compact");

// Chapter payload retained only while that chapter is in Book's cache.
struct LoadedDocument {
    std::string skeleton;
    std::string fragment;
    std::size_t fragmentInsertionOffset = 0;
    std::vector<WordIndex> wordIndex;

    std::size_t memoryUsage() const {
        return skeleton.capacity() + fragment.capacity() +
               wordIndex.capacity() * sizeof(WordIndex);
    }
};

// Lightweight metadata for every spine document, retained after open.
struct ContentDocument {
    std::string path;
    // Spine ordinal shared by the native skeleton and fragment.
    std::uint32_t index = 0;
    std::string placeholderId;
    std::map<std::string, std::uint64_t> anchorOffsets;
    std::uint64_t startPosition = 0;
    std::uint64_t endPosition = 0;
    std::uint64_t aidStart = 0;
};

struct ParsedContentDocument {
    ContentDocument document;
    std::shared_ptr<LoadedDocument> content;
};

// nextAid is shared by every spine document so generated XPath targets stay unique.
ParsedContentDocument parseContentDocument(const std::string& archivePath,
                                            const std::string& bytes,
                                            std::uint32_t index,
                                            std::uint64_t& nextAid,
                                            const InternalLinkMapper& internalLinkMapper,
                                            const ResourceLinkMapper& resourceLinkMapper,
                                            bool buildWordIndex = true);

} // namespace reader

} // namespace kindle_epub
#endif
