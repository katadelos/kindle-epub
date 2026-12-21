#include "providers.hpp"
#include "reader/text.hpp"
#include "support.hpp"

#include <cstddef>
#include <memory>
#include <vector>

namespace kindle_epub {
namespace {
using Mobi8SDK::IWord;
using Mobi8SDK::IWordIterator;
using Mobi8SDK::ManagedPtr;
using Mobi8SDK::Result;
using Mobi8SDK::SUCCESS;
using Mobi8SDK::WORD_END;

class EpubWord final : public IWord {
public:
    explicit EpubWord(const reader::Word& word) : word_(word) {}

    const unsigned char* get() const override {
        return bytes(word_.text);
    }
    unsigned long getPosition() const override {
        return nativePosition(word_.position);
    }
    unsigned long getEndPosition() const override {
        return nativePosition(word_.endPosition);
    }
    bool hasLeadingSpace() const override {
        return word_.leadingSpace;
    }

private:
    reader::Word word_;
};

class EpubWordIterator final : public IWordIterator {
public:
    EpubWordIterator(const std::shared_ptr<const reader::Book>& book,
                     std::uint64_t position,
                     bool forward)
        : book_(book), forward_(forward) {
        seek(position);
    }

    bool hasNext() override {
        return valid_;
    }

    Result next(ManagedPtr<IWord>& output) override {
        if (!valid_) {
            output.reset();
            return WORD_END;
        }
        output.reset(new EpubWord(currentWord()));
        advance();
        return SUCCESS;
    }

    Result next(std::vector<ManagedPtr<IWord>>& output, int count) override {
        output.clear();
        if (count < 0) {
            return Mobi8SDK::INVALID_INDEX;
        }
        for (int i = 0; i < count && valid_; ++i) {
            output.push_back(ManagedPtr<IWord>(new EpubWord(currentWord())));
            advance();
        }
        return output.empty() && count != 0 ? WORD_END : SUCCESS;
    }

    Result gotoPosition(unsigned long position) override {
        if (position > book_->size()) {
            return Mobi8SDK::POSITION_OUT_OF_BOUND;
        }
        seek(position);
        return valid_ ? SUCCESS : WORD_END;
    }

    // Stock Mobi8WordIterator returns 1. KRF consumes this appended ABI slot
    // when it selects text-position behavior.
    unsigned long getWordIteratorType() override {
        return 1;
    }

private:
    void seek(std::uint64_t position) {
        content_.reset();
        valid_ = forward_ ? findFirstAfter(position) : findLastAtOrBefore(position);
    }

    // Position the cursor at the first word whose end is after position.
    bool findFirstAfter(std::uint64_t position) {
        const std::vector<reader::ContentDocument>& documents = book_->documents();
        std::size_t low = 0;
        std::size_t high = documents.size();
        while (low < high) {
            const std::size_t middle = low + (high - low) / 2;
            if (documents[middle].endPosition <= position) {
                low = middle + 1;
            } else {
                high = middle;
            }
        }
        for (std::size_t document = low; document < documents.size(); ++document) {
            const std::shared_ptr<const reader::LoadedDocument> content =
                book_->loadDocument(document);
            const reader::ContentDocument& metadata = documents[document];
            if (content->wordIndex.empty()) {
                continue;
            }
            if (metadata.startPosition > position) {
                documentIndex_ = document;
                wordIndex_ = 0;
                content_ = content;
                return true;
            }
            const std::uint64_t local = position - metadata.startPosition;
            std::size_t wordLow = 0;
            std::size_t wordHigh = content->wordIndex.size();
            while (wordLow < wordHigh) {
                const std::size_t middle = wordLow + (wordHigh - wordLow) / 2;
                if (content->wordIndex[middle].endOffset() <= local) {
                    wordLow = middle + 1;
                } else {
                    wordHigh = middle;
                }
            }
            if (wordLow < content->wordIndex.size()) {
                documentIndex_ = document;
                wordIndex_ = wordLow;
                content_ = content;
                return true;
            }
        }
        return false;
    }

    // Position the cursor at the last word whose start is at or before position.
    bool findLastAtOrBefore(std::uint64_t position) {
        const std::vector<reader::ContentDocument>& documents = book_->documents();
        std::size_t low = 0;
        std::size_t high = documents.size();
        while (low < high) {
            const std::size_t middle = low + (high - low) / 2;
            if (documents[middle].startPosition <= position) {
                low = middle + 1;
            } else {
                high = middle;
            }
        }
        for (std::size_t document = low; document > 0; --document) {
            const std::shared_ptr<const reader::LoadedDocument> content =
                book_->loadDocument(document - 1);
            const reader::ContentDocument& metadata = documents[document - 1];
            if (content->wordIndex.empty()) {
                continue;
            }
            if (metadata.endPosition <= position) {
                documentIndex_ = document - 1;
                wordIndex_ = content->wordIndex.size() - 1;
                content_ = content;
                return true;
            }
            const std::uint64_t local = position - metadata.startPosition;
            std::size_t wordLow = 0;
            std::size_t wordHigh = content->wordIndex.size();
            while (wordLow < wordHigh) {
                const std::size_t middle = wordLow + (wordHigh - wordLow) / 2;
                if (content->wordIndex[middle].startOffset() <= local) {
                    wordLow = middle + 1;
                } else {
                    wordHigh = middle;
                }
            }
            if (wordLow > 0) {
                documentIndex_ = document - 1;
                wordIndex_ = wordLow - 1;
                content_ = content;
                return true;
            }
        }
        return false;
    }

    void advance() {
        if (!content_) {
            valid_ = false;
            return;
        }
        const std::vector<reader::ContentDocument>& documents = book_->documents();
        if (forward_) {
            if (wordIndex_ + 1 < content_->wordIndex.size()) {
                ++wordIndex_;
                return;
            }
            for (std::size_t document = documentIndex_ + 1; document < documents.size();
                 ++document) {
                content_ = book_->loadDocument(document);
                if (!content_->wordIndex.empty()) {
                    documentIndex_ = document;
                    wordIndex_ = 0;
                    return;
                }
            }
        } else {
            if (wordIndex_ > 0) {
                --wordIndex_;
                return;
            }
            for (std::size_t document = documentIndex_; document > 0; --document) {
                content_ = book_->loadDocument(document - 1);
                if (!content_->wordIndex.empty()) {
                    documentIndex_ = document - 1;
                    wordIndex_ = content_->wordIndex.size() - 1;
                    return;
                }
            }
        }
        content_.reset();
        valid_ = false;
    }

    reader::Word currentWord() const {
        return reader::wordAt(book_->documents()[documentIndex_], *content_, wordIndex_);
    }

    std::shared_ptr<const reader::Book> book_;
    bool forward_;
    std::size_t documentIndex_{0};
    std::size_t wordIndex_{0};
    std::shared_ptr<const reader::LoadedDocument> content_;
    bool valid_{false};
};

} // namespace
Mobi8SDK::ManagedPtr<Mobi8SDK::IWordIterator> makeWordIterator(
    const std::shared_ptr<const reader::Book>& book, std::uint64_t position, bool forward) {
    return Mobi8SDK::ManagedPtr<Mobi8SDK::IWordIterator>(
        new EpubWordIterator(book, position, forward));
}
} // namespace kindle_epub
