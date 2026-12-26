#pragma once

#include <string>

namespace lyrics_text {

// Normalize JSON-escaped quotes in lyrics while preserving unrelated
// backslashes. A run of backslashes immediately before a quote is decoded as
// JSON pairs: one backslash plus a quote becomes a quote, while three
// backslashes plus a quote become a literal backslash plus a quote.
// Generic cache/metadata paths still use this for compatibility with lyrics
// written by older versions; it is intentionally not a general JSON decoder.
inline std::string unescape_quotes(const std::string &input) {
	std::string output;
	output.reserve(input.size());

	for (size_t i = 0; i < input.size();) {
		if (input[i] != '\\') {
			output.push_back(input[i++]);
			continue;
		}

		const size_t start = i;
		while (i < input.size() && input[i] == '\\') {
			++i;
		}
		const size_t count = i - start;
		if (i < input.size() && input[i] == '"') {
			output.append(count / 2, '\\');
			output.push_back('"');
			++i;
		}
		else {
			output.append(count, '\\');
		}
	}
	return output;
}

} // namespace lyrics_text
