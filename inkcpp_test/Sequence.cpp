#include "catch.hpp"
#include <story.h>
#include <runner.h>
#include <globals.h>
#include <snapshot.h>

#include <algorithm>
#include <string>
#include <vector>

using namespace ink::runtime;

SCENARIO("a shuffle once shows each element once", "[sequence]")
{
	GIVEN("a story with a two-element shuffle once")
	{
		std::unique_ptr<story> ink{story::from_file(INK_TEST_RESOURCE_DIR "ShuffleOnce.bin")};
		runner                 thread = ink->new_runner();

		WHEN("it is visited twice")
		{
			std::string first = thread->getall();
			thread->choose(0);
			std::string second = thread->getall();

			THEN("both elements are shown") { CHECK(first != second); }
		}
	}
}

namespace
{
std::string next_line(runner& thread)
{
	std::string line = thread->getall();
	if (thread->num_choices() == 1) {
		thread->choose(0);
	}
	return line;
}

bool is_permutation_of_abcd(std::vector<std::string> pass)
{
	std::sort(pass.begin(), pass.end());
	return pass == std::vector<std::string>{"a\n", "b\n", "c\n", "d\n"};
}
} // namespace

SCENARIO("a shuffle shows each element once per pass", "[sequence]")
{
	GIVEN("a story with a four-element shuffle")
	{
		std::unique_ptr<story> ink{story::from_file(INK_TEST_RESOURCE_DIR "ShuffleCycle.bin")};
		runner                 thread = ink->new_runner();

		WHEN("it is visited for three passes")
		{
			std::vector<std::vector<std::string>> passes(3);
			for (auto& pass : passes) {
				for (int i = 0; i < 4; ++i) {
					pass.push_back(next_line(thread));
				}
			}

			THEN("every pass contains every element exactly once")
			{
				for (const auto& pass : passes) {
					CHECK(is_permutation_of_abcd(pass));
				}
			}
			THEN("the passes are shuffled differently")
			{
				// holds for the seed used in the story, a new permutation is drawn for each pass
				CHECK_FALSE((passes[0] == passes[1] && passes[1] == passes[2]));
			}
		}
	}
}

SCENARIO("a shuffle continues its pass after loading a snapshot", "[sequence][snapshot]")
{
	GIVEN("a story with a four-element shuffle, visited twice")
	{
		std::unique_ptr<story> ink{story::from_file(INK_TEST_RESOURCE_DIR "ShuffleCycle.bin")};
		runner                 thread = ink->new_runner();
		next_line(thread);
		next_line(thread);

		WHEN("a snapshot is taken and loaded")
		{
			std::unique_ptr<snapshot> snap{thread->create_snapshot()};
			runner                    loaded = ink->new_runner_from_snapshot(*snap);

			THEN("it continues like the original")
			{
				for (int i = 0; i < 6; ++i) {
					CHECK(next_line(loaded) == next_line(thread));
				}
			}
		}
	}
}

SCENARIO("runners sharing globals share the shuffle permutation", "[sequence][multi-runner]")
{
	GIVEN("two runners with shared globals on a four-element shuffle")
	{
		std::unique_ptr<story> ink{story::from_file(INK_TEST_RESOURCE_DIR "ShuffleCycle.bin")};
		globals                shared = ink->new_globals();
		runner                 first  = ink->new_runner(shared);
		runner                 second = ink->new_runner(shared);

		WHEN("they visit the shuffle alternately")
		{
			std::vector<std::string> pass;
			pass.push_back(next_line(first));
			pass.push_back(next_line(second));
			pass.push_back(next_line(first));
			pass.push_back(next_line(second));

			THEN("together they show every element exactly once") { CHECK(is_permutation_of_abcd(pass)); }
		}
	}
}

SCENARIO("set_rng_seed determines shuffle order and random numbers", "[sequence][random]")
{
	GIVEN("a story with a shuffle and a random number, without SEED_RANDOM")
	{
		std::unique_ptr<story> ink{story::from_file(INK_TEST_RESOURCE_DIR "ShuffleRandom.bin")};

		WHEN("two runners with own globals get the same seed")
		{
			runner first  = ink->new_runner();
			runner second = ink->new_runner();
			first->set_rng_seed(42);
			second->set_rng_seed(42);

			THEN("they produce the same output")
			{
				for (int i = 0; i < 8; ++i) {
					CHECK(next_line(first) == next_line(second));
				}
			}
		}

		WHEN("the seed is set on shared globals or on a runner using them")
		{
			globals shared = ink->new_globals();
			runner  first  = ink->new_runner(shared);
			shared->set_rng_seed(42);
			std::vector<std::string> via_globals;
			for (int i = 0; i < 4; ++i) {
				via_globals.push_back(next_line(first));
			}

			globals other  = ink->new_globals();
			runner  second = ink->new_runner(other);
			second->set_rng_seed(42);

			THEN("both give the same output")
			{
				for (const auto& line : via_globals) {
					CHECK(next_line(second) == line);
				}
			}
		}

		WHEN("a snapshot is taken and loaded")
		{
			runner thread = ink->new_runner();
			thread->set_rng_seed(42);
			next_line(thread);
			next_line(thread);
			std::unique_ptr<snapshot> snap{thread->create_snapshot()};
			runner                    loaded = ink->new_runner_from_snapshot(*snap);

			THEN("shuffle and random numbers continue like the original")
			{
				for (int i = 0; i < 6; ++i) {
					CHECK(next_line(loaded) == next_line(thread));
				}
			}
		}
	}
}
