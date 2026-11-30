/* Copyright (c) 2024 Julian Benda
 *
 * This file is part of inkCPP which is released under MIT license.
 * See file LICENSE.txt or go to
 * https://github.com/JBenda/inkcpp for full license details.
 */

// Links only against the inkcpp runtime library (not inkcpp_compiler), to make sure
// the runtime has no hidden dependency on compiler symbols (see issue #175).

#include <story.h>
#include <runner.h>
#include <choice.h>
#include <globals.h>

#include <iostream>
#include <memory>
#include <string>

int main()
{
	using namespace ink::runtime;
	std::unique_ptr<story> ink{story::from_file(INK_TEST_RESOURCE_DIR "WhitespaceMode.bin")};
	runner                 thread = ink->new_runner();

	std::string out = thread->getall();
	if (out.empty() || thread->num_choices() != 1) {
		std::cerr << "unexpected story start: '" << out << "', " << thread->num_choices()
		          << " choices\n";
		return 1;
	}
	thread->choose(0);
	out = thread->getall();
	if (out.find("You picked.") == std::string::npos) {
		std::cerr << "unexpected output after choice: '" << out << "'\n";
		return 1;
	}
	return 0;
}
