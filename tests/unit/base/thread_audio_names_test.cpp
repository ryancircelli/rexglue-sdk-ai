// SPDX-License-Identifier: 0BSD
// Matching guest thread names against the audio_guest_threads prefix list.
#include "rex_test.h"

#include <rex/thread_audio.h>

using rex::thread::NameMatchesPrefixList;

REX_TEST_CASE("Empty list matches no thread", "[thread_audio]") {
  CHECK_FALSE(NameMatchesPrefixList("Sound Mix (F8000020)", ""));
  CHECK_FALSE(NameMatchesPrefixList("Sound Mix (F8000020)", " , ,"));
}

REX_TEST_CASE("Listed prefix matches the named thread with its handle suffix", "[thread_audio]") {
  CHECK(NameMatchesPrefixList("Sound Mix (F8000020)", "Sound Mix"));
  CHECK_FALSE(NameMatchesPrefixList("Render (F8000024)", "Sound Mix"));
  CHECK_FALSE(NameMatchesPrefixList("Sound (F8000024)", "Sound Mix"));
}

REX_TEST_CASE("Spaces around entries and empty entries are ignored", "[thread_audio]") {
  CHECK(NameMatchesPrefixList("Sound Mix (F8000020)", " Sound Mix "));
  CHECK(NameMatchesPrefixList("Sound Mix (F8000020)", ",, Stream ,  Sound Mix,"));
  CHECK(NameMatchesPrefixList("Stream (F8000028)", "Sound Mix, Stream"));
}
