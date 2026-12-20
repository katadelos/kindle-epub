#ifndef KINDLE_EPUB_MOBI8_BACKGROUND_HPP
#define KINDLE_EPUB_MOBI8_BACKGROUND_HPP

namespace kindle_epub {

// Ask the root catalogue worker to stop memory-heavy background services
// (Kindle Store and KFX readers) while an EPUB is open in cvm.
void suspendBackgroundForReading();
void resumeBackgroundAfterReading();

} // namespace kindle_epub

#endif
