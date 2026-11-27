#pragma once

#include <stddef.h>
#include <stdint.h>

// Documents to read on the device: Markdown (or plain text) files in /doc on
// the SD card, put there from the web interface or a computer. The reader in
// ui.cpp lays them out; this keeps the list, loads a document into PSRAM as
// ASCII, and remembers the page each one was left at.
// One document comes with the firmware: the user guide, docs/guide.md as it
// was when the firmware was built (scripts/embed_guide.py).

static const int MAX_DOCUMENTS = 64;
static const size_t MAX_DOCUMENT_BYTES = 512 * 1024;

struct Document {
    char fileName[48];
    char title[48]; // the first heading, or the file name
    uint32_t bytes;
};

// Keeps the user guide among the documents: writes it to /doc when the card
// has none or another version, so the guide in the library is always the one
// of this firmware. Nothing else in /doc is touched. Call after the card is
// mounted, before libraryScan().
void libraryInstallGuide();
// The quotes of the sleep screen are a document too, /doc/quotes.md, for the
// owner to change. Written from the built-in ones (quotes.h) when the card
// has none; one that is there is never touched.
void libraryInstallQuotes();
// One quote of that file at random, in the fonts' ASCII. False without a
// card, without the file or without a quote in it: the caller then takes a
// built-in one.
bool libraryPickQuote(char *quote, size_t quoteLen, char *source, size_t sourceLen);
bool libraryIsGuide(const char *fileName); // the firmware's own: it is not deleted or written over

void libraryScan(); // reads /doc (call after the card is mounted, and after uploads)
int libraryCount();
bool libraryGet(int index, Document &out); // by title

// The document's text, as ASCII with typographic punctuation mapped
// (curly quotes, dashes, ellipsis), in PSRAM until the next load or
// libraryUnload(). nullptr if it can't be read.
char *libraryLoad(int index, size_t &length);
void libraryUnload(); // gives the loaded text's memory back

// Indices change when the list is rescanned (an upload from the web), so
// these go by file name
int libraryFind(const char *fileName); // -1 if gone
int libraryLastPage(const char *fileName);
void librarySetLastPage(const char *fileName, int page);
bool libraryDelete(const char *fileName); // forgets its page too
const char *libraryDir();
