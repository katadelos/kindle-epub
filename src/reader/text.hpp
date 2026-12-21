#ifndef KINDLE_EPUB_TEXT_HPP
#define KINDLE_EPUB_TEXT_HPP
#include "reader/document.hpp"
namespace kindle_epub {
namespace reader {
// Positions are byte offsets in the serialized fragment consumed by the reader.
void indexDocumentAnchors(ContentDocument& document, const std::string& fragment);
void indexDocumentText(ContentDocument& document, LoadedDocument& content);
std::size_t wordCount(const LoadedDocument& content);
// Decodes one indexed word into a transient Word with book-global positions.
Word wordAt(const ContentDocument& document, const LoadedDocument& content, std::size_t index);
std::string wordText(const LoadedDocument& content, std::size_t index);
} // namespace reader
} // namespace kindle_epub
#endif
