/* Copyright (c) 2024 Julian Benda
 *
 * This file is part of inkCPP which is released under MIT license.
 * See file LICENSE.txt or go to
 * https://github.com/JBenda/inkcpp for full license details.
 */
#pragma once

#include "command.h"

#include <iostream>
#include <type_traits>

namespace ink
{
// Ink JSON names of each Command, indexed by Command. Defined in command.cpp.
// Only the compiler needs these, so they are kept out of the shared headers
// to keep the runtime free of a dependency on the compiler library.
extern const char* CommandStrings[];

inline std::ostream& operator<<(std::ostream& out, Command cmd)
{
	using number = std::underlying_type_t<Command>;
	out << CommandStrings[static_cast<number>(cmd)];

	return out;
}
} // namespace ink
