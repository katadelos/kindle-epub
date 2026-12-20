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
        for (std::size_t document = 0; document < book_->documents().size(); ++document) {
            const std::size_t count = book_->documents()[document].wordIndex.size();
            for (std::size_t index = 0; index < count; ++index) {
                WordRef ref = {static_cast<std::uint32_t>(document),
                               static_cast<std::uint32_t>(index)};
                words_.push_back(ref);
            }
        }
        seek(position);
    }

    bool hasNext() override {
        return cursor_ >= 0 && cursor_ < static_cast<std::ptrdiff_t>(words_.size());
    }

    Result next(ManagedPtr<IWord>& output) override {
        if (!hasNext()) {
            output.reset();
            return WORD_END;
        }
        output.reset(new EpubWord(wordFor(words_[static_cast<std::size_t>(cursor_)])));
        cursor_ += forward_ ? 1 : -1;
        return SUCCESS;
    }

    Result next(std::vector<ManagedPtr<IWord>>& output, int count) override {
        output.clear();
        if (count < 0) {
            return Mobi8SDK::INVALID_INDEX;
        }
        for (int i = 0; i < count && hasNext(); ++i) {
            output.push_back(ManagedPtr<IWord>(
                new EpubWord(wordFor(words_[static_cast<std::size_t>(cursor_)]))));
            cursor_ += forward_ ? 1 : -1;
        }
        return output.empty() && count != 0 ? WORD_END : SUCCESS;
    }

    Result gotoPosition(unsigned long position) override {
        if (position > book_->size()) {
            return Mobi8SDK::POSITION_OUT_OF_BOUND;
        }
        seek(position);
        return hasNext() ? SUCCESS : WORD_END;
    }

    // Stock Mobi8WordIterator returns 1. KRF consumes this appended ABI slot
    // when it selects text-position behavior.
    unsigned long getWordIteratorType() override {
        return 1;
    }

private:
    void seek(std::uint64_t position) {
        if (forward_) {
            cursor_ = static_cast<std::ptrdiff_t>(words_.size());
            for (std::size_t i = 0; i < words_.size(); ++i) {
                if (endPositionFor(words_[i]) > position) {
                    cursor_ = static_cast<std::ptrdiff_t>(i);
                    break;
                }
            }
        } else {
            cursor_ = -1;
            for (std::size_t i = 0; i < words_.size(); ++i) {
                if (positionFor(words_[i]) <= position) {
                    cursor_ = static_cast<std::ptrdiff_t>(i);
                } else {
                    break;
                }
            }
        }
    }

    struct WordRef {
        std::uint32_t document;
        std::uint32_t index;
    };

    const reader::ContentDocument& documentFor(const WordRef& ref) const {
        return book_->documents().at(ref.document);
    }
    std::uint64_t positionFor(const WordRef& ref) const {
        const reader::ContentDocument& document = documentFor(ref);
        return document.startPosition + document.wordIndex[ref.index].start;
    }
    std::uint64_t endPositionFor(const WordRef& ref) const {
        const reader::ContentDocument& document = documentFor(ref);
        return document.startPosition + document.wordIndex[ref.index].end;
    }
    reader::Word wordFor(const WordRef& ref) const {
        return reader::wordAt(documentFor(ref), ref.index);
    }

    std::shared_ptr<const reader::Book> book_;
    bool forward_;
    std::vector<WordRef> words_;
    std::ptrdiff_t cursor_{-1};
};

} // namespace
Mobi8SDK::ManagedPtr<Mobi8SDK::IWordIterator> makeWordIterator(
    const std::shared_ptr<const reader::Book>& book, std::uint64_t position, bool forward) {
    return Mobi8SDK::ManagedPtr<Mobi8SDK::IWordIterator>(
        new EpubWordIterator(book, position, forward));
}
} // namespace kindle_epub
