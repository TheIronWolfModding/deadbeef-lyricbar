#include "../src/lyrics_unescape.h"

#include <iostream>
#include <string>

namespace {

std::string quote_run(size_t backslashes) {
	return std::string(backslashes, '\\') + '"';
}

int failures = 0;

void expect(const std::string &input, const std::string &expected, const char *name) {
	const std::string actual = lyrics_text::unescape_quotes(input);
	if (actual != expected) {
		std::cerr << name << " failed\n";
		++failures;
	}
}

} // namespace

int main() {
	// Single backslash-quote is the legacy cache representation and must
	// continue to normalize to a plain quote.
	expect("say " + quote_run(1) + "hi" + quote_run(1), "say \"hi\"",
		"legacy escaped quotes");

	// JSON encoding of a literal backslash-quote uses three backslashes. It
	// must survive as one literal backslash plus a quote.
	expect("say " + quote_run(3) + "hi" + quote_run(3),
		"say " + quote_run(1) + "hi" + quote_run(1),
		"JSON literal backslash-quote");

	expect(quote_run(2), quote_run(1), "paired backslashes before quote");
	expect(std::string(2, '\\') + "path", std::string(2, '\\') + "path",
		"unrelated backslashes");
	expect("plain lyrics", "plain lyrics", "plain text");
	expect("", "", "empty input");

	return failures == 0 ? 0 : 1;
}
