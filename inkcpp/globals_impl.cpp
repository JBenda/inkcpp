/* Copyright (c) 2024 Julian Benda
 *
 * This file is part of inkCPP which is released under MIT license.
 * See file LICENSE.txt or go to
 * https://github.com/JBenda/inkcpp for full license details.
 */
#include "globals_impl.h"
#include "story_impl.h"
#include "runner_impl.h"
#include "snapshot_impl.h"
#include "system.h"
#include "types.h"
#include "value.h"

namespace ink::runtime::internal
{
globals_impl::globals_impl(const story_impl* story)
    : _num_containers(story->num_containers())
    , _turn_cnt{0}
    , _visit_counts(visit_count(), visit_count_null_value)
    , _owner(story)
    , _runners_start(nullptr)
    , _lists(story->list_meta())
    , _globals_initialized(false)
{
	_visit_counts.resize(_num_containers);
#ifdef INK_ENABLE_CSTD
	set_rng_seed(static_cast<uint32_t>(time(NULL)));
#endif
	if (_lists) {
		// initialize static lists
		_lists.init_static_list_flags(_owner->lists(), _variables);
	}
}

void globals_impl::visit(uint32_t container_id)
{
	_visit_counts.set(container_id, {_visit_counts[container_id].visits + 1, 0});
}

uint32_t globals_impl::visits(uint32_t container_id) const
{
	return _visit_counts[container_id].visits;
}

uint32_t globals_impl::turns() const { return _turn_cnt; }

void globals_impl::turn()
{
	++_turn_cnt;
	for (size_t i = 0; i < _visit_counts.capacity(); ++i) {
		visit_count visits = _visit_counts[i];
		if (visits.turns != -1) {
			visits.turns += 1;
			_visit_counts.set(i, visits);
		}
	}
}

uint32_t globals_impl::turns(uint32_t container_id) const
{
	return _visit_counts[container_id].turns;
}

void globals_impl::add_runner(const runner_impl* runner)
{
	// cache start of list
	auto first = _runners_start;

	// create new entry as start, linked to the previous start
	_runners_start = new runner_entry{runner, first};
}

void globals_impl::remove_runner(const runner_impl* runner)
{
	// iterate linked list
	runner_entry* prev = nullptr;
	auto          iter = _runners_start;
	while (iter != nullptr) {
		if (iter->object == runner) {
			// Fixup next pointer
			if (prev != nullptr)
				prev->next = iter->next;
			else
				_runners_start = iter->next;

			// delete
			delete iter;
			return;
		}

		// move on to next entry
		prev = iter;
		iter = iter->next;
	}
}

void globals_impl::set_variable(hash_t name, const value& val)
{
	ink::optional<value> old_var   = ink::nullopt;
	value*               p_old_var = get_variable(name);
	if (p_old_var != nullptr) {
		old_var = *p_old_var;
	}

	_variables.set(name, val);

	for (auto& callback : _callbacks) {
		if (callback.name == name) {
			if (old_var.has_value()) {
				callback.operation->call(
				    val.to_interface_value(lists()), {old_var->to_interface_value(lists())}
				);
			} else {
				callback.operation->call(val.to_interface_value(lists()), ink::nullopt);
			}
		}
	}
}

const value* globals_impl::get_variable(hash_t name) const { return _variables.get(name); }

value* globals_impl::get_variable(hash_t name) { return _variables.get(name); }

optional<ink::runtime::value> globals_impl::get_var(hash_t name) const
{
	auto* var = get_variable(name);
	if (! var) {
		return nullopt;
	}
	return {var->to_interface_value(_lists)};
}

bool globals_impl::set_var(hash_t name, const ink::runtime::value& val)
{
	auto* var = get_variable(name);
	if (! var) {
		return false;
	}
	ink::runtime::value old_val = var->to_interface_value(lists());

	bool ret = false;
	if (val.type == ink::runtime::value::Type::String) {
		if (! (var->type() == value_type::none || var->type() == value_type::string)) {
			return false;
		}
		size_t size = 0;
		char*  ptr;
		for (const char* i = val.get<runtime::value::Type::String>(); *i; ++i) {
			++size;
		}
		char* new_string = strings().create(size + 1);
		strings().mark_used(new_string);
		ptr = new_string;
		for (const char* i = val.get<runtime::value::Type::String>(); *i; ++i) {
			*ptr++ = *i;
		}
		*ptr = 0;
		*var = value{}.set<value_type::string>(static_cast<const char*>(new_string), true);
		ret  = true;
	} else {
		ret = var->set(val);
	}

	for (auto& callback : _callbacks) {
		if (callback.name == name) {
			callback.operation->call(val, {old_val});
		}
	}

	return ret;
}

void globals_impl::internal_observe(hash_t name, callback_base* callback)
{
	_callbacks.push() = Callback{name, callback};
	if (_globals_initialized) {
		value* p_var = _variables.get(name);
		inkAssert(
		    p_var != nullptr,
		    "Global variable to observe does not exists after initiliazation. This variable will "
		    "therofe not get any value."
		);
		callback->call(p_var->to_interface_value(lists()), ink::nullopt);
	}
}

void globals_impl::initialize_globals(runner_impl* run)
{
	// If no way to move there, then there are no globals.
	if (! run->move_to(hash_string("global decl"))) {
		_globals_initialized = true;
		return;
	}

	// execute one line to startup the globals
	run->getline_silent();
	_globals_initialized = true;
}

void globals_impl::gc()
{
	// Mark all strings as unused
	_strings.clear_usage();
	_lists.clear_usage();

	// Iterate runners and mark their strings
	auto iter = _runners_start;
	while (iter != nullptr) {
		iter->object->mark_used(_strings, _lists);
		iter = iter->next;
	}

	// Mark our own strings
	_variables.mark_used(_strings, _lists);

	// run garbage collection
	_strings.gc();
	_lists.gc();
}

void globals_impl::save()
{
	_visit_counts.save();
	_variables.save();
	_story_seed_backup = _story_seed;
	_rng_backup        = _rng.get_state();
}

void globals_impl::restore()
{
	_visit_counts.restore();
	_variables.restore();
	_story_seed = _story_seed_backup;
	_rng.srand(_rng_backup);
}

void globals_impl::forget()
{
	_visit_counts.forget();
	_variables.forget();
}

snapshot* globals_impl::create_snapshot() const { return new snapshot_impl(*this); }

bool globals_impl::can_be_migrated() const
{
	return _visit_counts.can_be_migrated() && _strings.can_be_migrated() && _lists.can_be_migrated()
	    && _variables.can_be_migrated();
}

size_t globals_impl::snap(unsigned char* data, const snapper& snapper) const
{
	unsigned char* ptr = data;
	inkAssert(_num_containers == _visit_counts.capacity(), "Should be equal!");
	inkAssert(
	    _globals_initialized,
	    "Only support snapshot of globals with runner! or you don't need a snapshot for this state"
	);
	ptr = snap_write(ptr, _turn_cnt, data != nullptr);
	ptr = snap_write(ptr, _story_seed, data != nullptr);
	ptr = snap_write(ptr, _rng.get_state(), data != nullptr);
	ptr += _visit_counts.snap(data ? ptr : nullptr, snapper);
	for (unsigned i = 0; i < _visit_counts.capacity(); ++i) {
		ptr = snap_write(ptr, _owner->container_data(i)._hash, data != nullptr);
	}
	ptr += _strings.snap(data ? ptr : nullptr, snapper);
	ptr += _lists.snap(data ? ptr : nullptr, snapper);
	ptr += _variables.snap(data ? ptr : nullptr, snapper);
	return static_cast<size_t>(ptr - data);
}

const unsigned char* globals_impl::snap_load(const unsigned char* ptr, const loader& loader)
{
	_globals_initialized = true;
	ptr                  = snap_read(ptr, _turn_cnt);
	ptr                  = snap_read(ptr, _story_seed);
	uint32_t rng_state;
	ptr = snap_read(ptr, rng_state);
	_rng.srand(rng_state);
	ptr                 = _visit_counts.snap_load(ptr, loader);
	size_t old_capacity = _visit_counts.loaded_capacity();
	// shuffle values if needed
	if (loader.migrate) {
		// extend array if needed
		if (_visit_counts.capacity() < _owner->num_containers()) {
			_visit_counts.resize(_owner->num_containers());
		}
		_visit_counts.save();
		for (size_t i = 0; i < old_capacity; ++i) {
			_visit_counts.set(i, visit_count());
		}
	}

	inkAssert(
	    _visit_counts.capacity() >= _owner->num_containers(),
	    "Missmatching number of tracked containers."
	);
	for (size_t i = 0; i < old_capacity; ++i) {
		hash_t path;
		ptr = snap_read(ptr, path);
		if (! loader.migrate) {
			// Not migrating, so this is the story the snapshot was taken from and the counts were loaded
			// in container order. The stored hash only confirms that; it cannot be used to look the
			// container up again. A tracked container without a name of its own (a sequence) stores
			// hash 0, and named containers below an indexed one can share a name, so the lookup finds
			// nothing or a different container.
			inkAssert(
			    _owner->container_data(i)._hash == path,
			    "Snapshot does not match this story: tracked container %u differs.", ( unsigned ) i
			);
			continue;
		}
		container_t c_id         = ~0U;
		ip_t        container_ip = _owner->find_offset_for(path);
		bool        found        = container_ip != nullptr
		          && _owner->find_container_id(
		              static_cast<uint32_t>(container_ip - _owner->instructions()), c_id
		          );
		if (found) {
			_visit_counts.set(c_id, _visit_counts.get_old(i));
		}
	}
	if (loader.migrate) {
		_visit_counts.forget();
		_visit_counts.resize(_num_containers);
	}
	inkAssert(
	    _num_containers == _visit_counts.capacity(),
	    "errer when loading visit counts, story file dont match snapshot!"
	);
	ptr = _strings.snap_load(ptr, loader);
	ptr = _lists.snap_load(ptr, loader);
	ptr = _variables.snap_load(ptr, loader);
	return ptr;
}

bool globals_impl::migrate_new_globals(
    const loader& loader, globals_impl& new_globals, const char* list_metadata
)
{
	if (! _variables.migrate(new_globals._variables)) {
		return false;
	}
	if (_lists && ! loader.old_ref_table) {
		if (! _lists.create_match_lut(
		        list_metadata, loader.list_list_matches, loader.list_value_matches, loader.old_ref_table
		    )) {
			return false;
		}
	}
	if (_lists) {
		_lists.init_static_list_flags(_owner->lists(), _variables);
		if (! _lists.migrate_variables(
		        loader.list_old_new_map, loader.list_list_matches, loader.list_value_matches,
		        *loader.old_ref_table, _variables
		    )) {
			return false;
		}
	}
	return true;
}

config::statistics::global globals_impl::statistics() const
{
	return {
	    _variables.statistics(), _callbacks.statistics(), _lists.statistics(), _strings.statistics()
	};
}

} // namespace ink::runtime::internal
