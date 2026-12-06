// Case folding for file names, as HFS+ compares them: lookups ignore case
// and keep the spelling a name was created with.
#pragma once

#include <string>
#include <string_view>

namespace champagne::kernel::bsd {

// `name` with every letter in its lower-case form (UTF-8 in and out). Folds
// ASCII, Latin-1, Latin Extended-A, Greek and Cyrillic; HFS+ folds the rest
// of Unicode too, and also compares names in decomposed form, which this
// doesn't (names created by the guest are already decomposed).
std::string fold_name(std::string_view name);

}  // namespace champagne::kernel::bsd
