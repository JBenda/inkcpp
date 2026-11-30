/* Copyright (c) 2024 Julian Benda
 *
 * This file is part of inkCPP which is released under MIT license.
 * See file LICENSE.txt or go to
 * https://github.com/JBenda/inkcpp for full license details.
 */
#include "runner_impl.h"

#include "choice.h"
#include "command.h"
#include "globals_impl.h"
#include "header.h"
#include "snapshot_impl.h"
#include "story_impl.h"
#include "string_utils.h"
#include "system.h"
#include "types.h"
#include "value.h"

#ifdef INK_ENABLE_STL
#	include <iomanip>
#endif

namespace ink::runtime
{
#ifdef INK_ENABLE_STL
static void write_hash(std::ostream& out, ink::hash_t value)
{
	using namespace std;

	ios::fmtflags state{out.flags()};
	out << "0x" << hex << setfill('0') << setw(8) << static_cast<uint32_t>(value);
	out.flags(state);
}
#endif

const choice* runner_interface::get_choice(size_t index) const
{
	inkAssert(index < num_choices(), "Choice out of bounds!");
	return begin() + index;
}

size_t runner_interface::num_choices() const { return static_cast<size_t>(end() - begin()); }
} // namespace ink::runtime

namespace ink::runtime::internal
{

void runner_impl::set_rng_seed(uint32_t seed) { _globals->set_rng_seed(seed); }

hash_t runner_impl::get_current_knot() const
{
	return _current_knot_id == ~0U ? 0 : _story->container_data(_current_knot_id)._hash;
}

template<>
value* runner_impl::get_var<runner_impl::Scope::GLOBAL>(hash_t variableName)
{
	return _globals->get_variable(variableName);
}

template<>
value* runner_impl::get_var<runner_impl::Scope::LOCAL>(hash_t variableName)
{
	value* ret = _stack.get(variableName);
	if (! ret) {
		return nullptr;
	}
	if (ret->type() == value_type::value_pointer) {
		auto [name, ci] = ret->get<value_type::value_pointer>();
		inkAssert(ci == 0, "only Global pointer are allowd on the _stack!");
		return get_var<runner_impl::Scope::GLOBAL>(name);
	}
	return ret;
}

template<>
value* runner_impl::get_var<runner_impl::Scope::NONE>(hash_t variableName)
{
	value* ret = get_var<Scope::LOCAL>(variableName);
	if (ret) {
		return ret;
	}
	return get_var<Scope::GLOBAL>(variableName);
}

template<runner_impl::Scope Hint>
const value* runner_impl::get_var(hash_t variableName) const
{
	return const_cast<runner_impl*>(this)->get_var<Hint>(variableName);
}

template<>
void runner_impl::set_var<runner_impl::Scope::GLOBAL>(
    hash_t variableName, const value& val, bool is_redef
)
{
	if (is_redef) {
		value* src = _globals->get_variable(variableName);
		_globals->set_variable(variableName, src->redefine(val, _globals->lists()));
	} else {
		_globals->set_variable(variableName, val);
	}
}

const value* runner_impl::dereference(const value& val)
{
	if (val.type() != value_type::value_pointer) {
		return &val;
	}

	auto [name, ci] = val.get<value_type::value_pointer>();
	if (ci == 0) {
		return get_var<Scope::GLOBAL>(name);
	}
	return _stack.get_from_frame(ci, name);
}

template<>
void runner_impl::set_var<runner_impl::Scope::LOCAL>(
    hash_t variableName, const value& val, bool is_redef
)
{
	if (val.type() == value_type::value_pointer) {
		inkAssert(is_redef == false, "value pointer can only use to initelize variable!");
		auto [name, ci] = val.get<value_type::value_pointer>();
		if (ci == 0) {
			_stack.define(variableName, val);
		} else {
			const value* dref = dereference(val);
			if (dref == nullptr) {
				value v   = val;
				auto  ref = v.get<value_type::value_pointer>();
				v.set<value_type::value_pointer>(ref.name, 0);
				_stack.define(variableName, v);
			} else {
				_ref_stack.define(variableName, val);
				_stack.define(variableName, *dref);
			}
		}
	} else {
		if (is_redef) {
			value* src = _stack.get(variableName);
			inkAssert(src != nullptr, "Tried to redefine a non existing local variable.");
			if (src->type() == value_type::value_pointer) {
				auto [name, ci] = src->get<value_type::value_pointer>();
				inkAssert(ci == 0, "Only global pointer are allowed on _stack!");
				set_var<Scope::GLOBAL>(
				    name, get_var<Scope::GLOBAL>(name)->redefine(val, _globals->lists()), true
				);
			} else {
				_stack.set(variableName, src->redefine(val, _globals->lists()));
			}
		} else {
			_stack.define(variableName, val);
		}
	}
}

template<>
void runner_impl::set_var<runner_impl::Scope::NONE>(
    hash_t variableName, const value& val, bool is_redef
)
{
	inkAssert(is_redef, "define set scopeless variables!");
	if (_stack.get(variableName)) {
		return set_var<Scope::LOCAL>(variableName, val, is_redef);
	} else {
		return set_var<Scope::GLOBAL>(variableName, val, is_redef);
	}
}

template<typename T>
inline T runner_impl::read(optional<ip_t> pos)
{
	ip_t ptr = pos.value_or(_ptr);
	// Sanity
	inkAssert(ptr + sizeof(T) <= _story->end(), "Unexpected EOF in Ink execution");

	// Read memory
	T val = *( const T* ) ptr;

	// Advance ip
	if (! pos.has_value()) {
		_ptr += sizeof(T);
	}

	// Return
	return val;
}

template<>
inline const char* runner_impl::read(optional<ip_t> pos)
{
	offset_t str = read<offset_t>(pos);
	return _story->string(str);
}

choice& runner_impl::add_choice()
{
	inkAssert(
	    config::maxChoices < 0 || _choices.size() < static_cast<size_t>(abs(config::maxChoices)),
	    "Ran out of choice storage!"
	);
	return _choices.push();
}

void runner_impl::clear_choices()
{
	// TODO: Garbage collection? ? which garbage ?
	_fallback_choice = nullopt;
	_choices.clear();
}

snap_tag& runner_impl::add_tag(const char* value, tags_level where)
{
	int end      = static_cast<int>(where) + 1;
	int position = _tags_begin[end];
	for (size_t i = end; i < _tags_begin.capacity(); ++i) {
		_tags_begin.set(i, _tags_begin[i] + 1);
	}
	return _tags.insert(position) = value;
}

void runner_impl::copy_tags(tags_level src, tags_level dst)
{
	inkAssert(dst < src, "Only support copieng to higher state!");
	size_t old_size = _tags.size();
	size_t idx      = _tags_begin[static_cast<int>(src)];
	size_t n        = _tags_begin[static_cast<int>(src) + 1] - idx;
	size_t idy      = _tags_begin[static_cast<int>(dst) + 1];
	for (size_t i = 0; i < n; ++i) {
		_tags.insert(idy + n) = _tags[idx + i * 2];
	}
	for (size_t i = static_cast<int>(dst) + 1; i < _tags_begin.capacity(); ++i) {
		_tags_begin.set(i, _tags_begin[i] + n);
	}
	inkAssert(_tags.size() == old_size + n, "Expected n new elements");
}

void runner_impl::assign_tags(std::initializer_list<tags_level> wheres)
{
	size_t old_size = _tags.size();
	size_t idy      = _tags_begin[static_cast<int>(tags_level::UNKNOWN)];
	size_t end      = _tags_begin[static_cast<int>(tags_level::UNKNOWN) + 1];
	size_t n        = end - idy;
	if (n == 0) {
		return;
	}
	for (const tags_level& where : wheres) {
		size_t idx = _tags_begin[static_cast<int>(where) + 1];
		idy        = _tags_begin[static_cast<int>(tags_level::UNKNOWN)];
		end        = _tags_begin[static_cast<int>(tags_level::UNKNOWN) + 1];
		inkAssert(n == end - idy, "Same size in each iteration");
		// Reclassifying pending tags may reach into the region a later, still
		// active save point already considers committed (e.g. a save() taken
		// while these tags were still unresolved). Rebase the save point so it
		// keeps enclosing this data instead of tripping the insert guard, but
		// only if that data is still the pending UNKNOWN tags being moved here.
		_tags.rebase_save(idx, [idy](size_t i) { return i >= idy; });
		for (size_t i = 0; i < n; ++i) {
			const char* tag       = _tags[idy + i * 2];
			_tags.insert(idx + i) = tag;
		}
		for (size_t i = static_cast<int>(where) + 1; i < _tags_begin.capacity(); ++i) {
			_tags_begin.set(i, _tags_begin[i] + n);
		}
	}
	_tags_begin.set(
	    static_cast<int>(tags_level::UNKNOWN) + 1, _tags_begin[static_cast<int>(tags_level::UNKNOWN)]
	);
	_tags.resize(_tags_begin[static_cast<int>(tags_level::UNKNOWN)]);

	inkAssert(_tags.size() == old_size + (wheres.size() - 1) * n, "Expected to preserve size!");
}

void runner_impl::clear_tags(tags_clear_level which)
{
	// clear all tags begin which we do not want to keep
	//
	// resize to first other field which begins which should not be cleared
	switch (which) {
		case tags_clear_level::KEEP_NONE:
			_tags.clear();
			for (size_t i = 0; i < _tags_begin.capacity(); ++i) {
				_tags_begin.set(i, 0);
			}
			break;
		case tags_clear_level::KEEP_GLOBAL_AND_UNKNOWN:
			_tags.remove(
			    _tags_begin[static_cast<int>(tags_level::KNOT)],
			    _tags_begin[static_cast<int>(tags_level::UNKNOWN)]
			);
			for (size_t i = static_cast<int>(tags_level::KNOT); i < _tags_begin.capacity(); ++i) {
				_tags_begin.set(i, _tags_begin[static_cast<int>(tags_level::KNOT)]);
			}
			_tags_begin.set(static_cast<int>(tags_level::UNKNOWN) + 1, _tags.size());
			break;
		case tags_clear_level::KEEP_KNOT:
			_tags.resize(_tags_begin[static_cast<int>(tags_level::KNOT) + 1]);
			for (size_t i = static_cast<int>(tags_level::KNOT) + 2; i < _tags_begin.capacity(); ++i) {
				_tags_begin.set(i, _tags_begin[static_cast<int>(tags_level::KNOT) + 1]);
			}
			break;
		default: inkAssert(false, "Unhandeld clear type %d for tags.", static_cast<int>(which));
	}
}

void runner_impl::close_dangling_tag()
{
	const size_t marker = _output.find_first_of([](const value& v) {
		return v.type() == value_type::marker && v.get<value_type::marker>() == marker_kind::start_tag;
	});
	if (marker != _output.npos) {
		_output.commit_marker_extraction();
		add_tag(_output.get_alloc<true>(_globals->strings(), _globals->lists()), tags_level::UNKNOWN);
	}
}

void runner_impl::fetch_tags(ip_t begin)
{
	ip_t iter = begin;
	if (read<Command>(iter) == Command::START_CONTAINER_MARKER) {
		iter += 6;
	}
	while (read<Command>(iter) == Command::START_TAG) {
		// skip non-trivial tags (constant string only)
		if (read<Command>(iter + 6) != Command::STR || read<Command>(iter + 12) != Command::END_TAG) {
			while (read<Command>(iter) != Command::END_TAG) {
				iter += 6;
			}
			iter += 6;
			continue;
		}
		// store tags in dynamic data, too keep migratable stories on the table
		// TODO: maybe let tags live on the static data again.
		char* tag_value = _globals->strings().duplicate(read<const char*>(iter + 6 + 2));
		char* end       = clean_string<true, true>(
        tag_value, tag_value + c_str_len(tag_value), _output.get_whitespace_mode()
    );
		*end = 0;
		add_tag(tag_value, tags_level::UNKNOWN);
		iter += 18;
	}
}

void runner_impl::jump(ip_t dest, bool record_visits, bool track_knot_visit, bool preserve_turns)
{
	// Optimization: if we are _is_falling, then we can
	//  _should be_ able to safely assume that there is nothing to do here. A falling
	//  divert should only be taking us from a container to that same container's end point
	//  without entering any other containers
	// OR IF if target is same position do nothing
	// could happend if jumping to and of an unnamed container
	if (dest == _ptr) {
		return;
	}

	// Discard old stack, preserving save region.
	while (! _container.empty()) {
		_container.pop();
	}

	// Record location and jump.
	const uint32_t current_offset
	    = _ptr != nullptr ? static_cast<uint32_t>(_ptr - _story->instructions()) : ~0U;
	_ptr = dest;

	// Find the container at or before dest, which will become the top of the post-jump stack.
	const uint32_t    dest_offset = static_cast<uint32_t>(dest - _story->instructions());
	const container_t dest_id     = _story->find_container_for(dest_offset);

	// If there's no destination container, stop.
	if (dest_id == ~0U)
		return;

	// Are we entering the new container at its start?
	using container_data_t                 = ink::internal::container_data_t;
	const container_data_t& dest_container = _story->container_data(dest_id);
	if (dest_offset == dest_container._start_offset) {
		// Record direct jump to non-knot if requested. (Knots handled below.)
		if (! preserve_turns && record_visits && ! dest_container.knot()) {
			_globals->visit(dest_id);
		}

		// Consume instruction so we don't process it again during normal flow. (We need to do this here
		// to know if it should be tracked or not.)
		_ptr += 6;
	}

	// If we're tracking knots, we only want the first one.
	bool first_knot = track_knot_visit;

	// Assemble temp stack in reverse order by traversing container tree.
	container_t stack[abs(config::limitContainerDepth)];
	uint32_t    depth = 0;
	for (container_t id = dest_id; id != ~0U; /* advance in body */) {
		// Append to stack.
		inkAssert(depth < abs(config::limitContainerDepth), "Container depth limit exceeded in jump!");
		stack[depth++] = id;

		// Find container for this ID.
		const container_data_t& container = _story->container_data(id);

		// Is this a new knot?
		if (container.knot() && ! container.contains(current_offset)) {
			// Named knots/stitches need special handling - their visit counts are updated wherever the
			// story enters them,
			//	and we generally need to know which knot we're in, for tagging, unless we're jumping to a
			// tunnel or similar
			// which suppresses knot tracking.
			//
			// Ink has a rule about incrementing visit counts when you jump to the top of a knot, which
			// seems to need to override inkcpp's knot_visit flag.
			if (! preserve_turns && (track_knot_visit || container._start_offset == dest_offset)) {
				_globals->visit(id);
			}

			// If tracking, update with the first knot we encounter, which is the one closest to the top
			// of the new stack.
			if (first_knot) {
				_current_knot_id = id;
				_entered_knot    = true;
				first_knot       = false;
			}
		}

		// Next one.
		id = container._parent;
	}

	// Reverse order onto final stack.
	for (uint32_t d = 0; d < depth; ++d) {
		_container.push(stack[depth - 1 - d]);
	}
}

template<frame_type type>
void runner_impl::start_frame(uint32_t target)
{
	if constexpr (type == frame_type::function) {
		// add a function start marker
		_output << values::func_start;
	}
	// Push next address onto the callstack
	{
		offset_t address = static_cast<offset_t>(_ptr - _story->instructions());
		_stack.push_frame<type>(address, _evaluation_mode);
		_ref_stack.push_frame<type>(address, _evaluation_mode);
	}
	_evaluation_mode = false; // unset eval mode when enter function or tunnel

	// Always record visits
	const bool record_visits = true;

	// Do we visit the knot? We need to visit anything that can have knot tags.
	const bool track_knot_visit = type != frame_type::function;

	// Do the jump
	inkAssert(_story->instructions() + target < _story->end(), "Diverting past end of story data!");
	jump(_story->instructions() + target, record_visits, track_knot_visit);
}

frame_type runner_impl::execute_return()
{
	// Pop the callstack
	_ref_stack.fetch_values(_stack);
	frame_type type;
	offset_t   offset = _stack.pop_frame(&type, _evaluation_mode);
	_ref_stack.push_values(_stack);
	{
		frame_type t;
		bool       eval;
		// TODO: write all refs to new frame
		offset_t   o = _ref_stack.pop_frame(&t, eval);
		inkAssert(
		    o == offset && t == type && eval == _evaluation_mode,
		    "_ref_stack and _stack should be in frame sync!"
		);
	}

	// SPECIAL: On function, do a trim
	if (type == frame_type::function) {
		_output << values::func_end;
	} else if (type == frame_type::tunnel) {
		// if we return but there is a divert target on top of
		// the evaluation stack, we should follow this instead
		// inkproof: I060
		if (! _eval.is_empty() && _eval.top().type() == value_type::divert) {
			start_frame<frame_type::tunnel>(_eval.pop().get<value_type::divert>());
			return type;
		}
	}

	// Never record visits
	const bool record_visits = false;

	// Do we visit the knot? This needs to match what we tracked in start_frame.
	const bool track_knot_visit = type != frame_type::function;

	// Returns should never update visit counts.
	const bool preserve_turns = true;

	// Jump to the old offset
	inkAssert(
	    _story->instructions() + offset < _story->end(),
	    "Callstack return is outside bounds of story!"
	);
	jump(_story->instructions() + offset, record_visits, track_knot_visit, preserve_turns);

	// Return frame type
	return type;
}

runner_impl::runner_impl(const story_impl* data, globals global)
    : _story(data)
    , _globals(global.cast<globals_impl>())
    , _operations(
          global.cast<globals_impl>()->strings(), global.cast<globals_impl>()->lists(),
          global.cast<globals_impl>()->rng(), *global.cast<globals_impl>(), *data,
          static_cast<const runner_interface&>(*this)
      )
    , _ptr(_story->instructions())
    , _backup(nullptr)
    , _done(nullptr)
    , _evaluation_mode{false}
    , _choices()
    , _tags_begin(0, ~0)
    , _container(~0U)
{

	// register with globals
	_globals->add_runner(this);
	if (_globals->lists()) {
		_output.set_list_meta(_globals->lists());
	}

	// initialize globals if necessary
	if (! _globals->are_globals_initialized()) {
		_globals->initialize_globals(this);

		// Set us back to the beginning of the story
		reset();
		_ptr = _story->instructions();
	}
}

runner_impl::~runner_impl()
{
	// unregister with globals
	if (_globals.is_valid()) {
		_globals->remove_runner(this);
	}
}

#if defined(INK_ENABLE_STL) || defined(INK_ENABLE_UNREAL)

runner_impl::line_type runner_impl::getline()
{
	// Advance interpreter one line and write to output
	advance_line();

#	ifdef INK_ENABLE_STL
	line_type result{_output.get()};
#	elif defined(INK_ENABLE_UNREAL)
	line_type result{UTF8_TO_TCHAR(_output.get_alloc(_globals->strings(), _globals->lists()))};
#	else
#		error unsupported constraints for getline
#	endif

	// Fall through the fallback choice, if available
	if (! has_choices() && _fallback_choice) {
		choose(~0U);
	}
	inkAssert(_output.is_empty(), "Output should be empty after getline!");

	return result;
}

runner_impl::line_type runner_impl::getall()
{
#	ifdef INK_ENABLE_STL
	if (_debug_stream != nullptr) {
		_debug_stream->clear();
	}
#	endif

	line_type result{};

	while (can_continue()) {
		result += getline();
	}
	inkAssert(_output.is_empty(), "Output should be empty after getall!");

	return result;
}

#endif

#ifdef INK_ENABLE_STL
void runner_impl::getline(std::ostream& out) { out << getline(); }

void runner_impl::getall(std::ostream& out)
{
	// Advance interpreter and write lines to output
	while (can_continue()) {
		out << getline();
	}
	inkAssert(_output.is_empty(), "Output should be empty after getall!");
}
#endif

void runner_impl::advance_line()
{
	clear_tags(tags_clear_level::KEEP_KNOT);

	// Step while we still have instructions to execute
	while (_ptr != nullptr) {
		// Stop if we hit a new line
		if (line_step()) {
			break;
		}
	}

	// can be in save state becaues of choice
	// Garbage collection TODO: How often do we want to do this?
	if (_saved) {
		restore();
	}
	if (_output.saved()) {
		_output.restore();
	}
	_globals->gc();
}

bool runner_impl::can_continue() const { return _ptr != nullptr && ! has_choices(); }

void runner_impl::choose(size_t index)
{
	if (has_choices()) {
		inkAssert(index < _choices.size(), "Choice index out of range");
	} else if (! _fallback_choice) {
		inkAssert(false, "No choice and no Fallbackchoice!! can not choose");
	}
	_globals->turn();
	// Get the choice
	const auto& c = has_choices() ? _choices[index] : _fallback_choice.value();

	// Get its thread
	thread_t choiceThread = c._thread;

	// Figure out where our previous pointer was for that thread
	ip_t prev = nullptr;
	if (choiceThread == ~0U) {
		prev = _done;
	} else {
		prev = _threads.get(choiceThread);
	}

	// Make sure we have a previous pointer
	inkAssert(prev != nullptr, "No 'done' point recorded before finishing choice output");

	// Move to the previous pointer so we track our movements correctly
	{
		const bool record_visits    = false;
		const bool track_knot_visit = false;
		jump(prev, record_visits, track_knot_visit);
	}
	_done = nullptr;

	// Collapse callstacks to the correct thread
	_stack.collapse_to_thread(c._scope_thread);
	_ref_stack.collapse_to_thread(c._scope_thread);
	_threads.clear();
	_eval.clear();

	// Jump to destination and clear choice list
	const bool record_visits    = true;
	const bool track_knot_visit = false;
	jump(_story->instructions() + c.path(), record_visits, track_knot_visit);
	clear_choices();
	_entered_knot = false;
}

void runner_impl::getline_silent()
{
	// advance and clear output stream
	advance_line();
	_output.clear();
}

snapshot* runner_impl::create_snapshot() const { return _globals->create_snapshot(); }

bool runner_impl::can_be_migrated() const
{
	if (_choices.size()) {
		return false;
	}
	if (_entered_knot) {
		return false;
	}
	hash_t c_hash = 0;
	if (_ptr != nullptr && _ptr >= _story->instructions() + 6) {
		// Use find_migration_hash so that named-but-untracked containers (e.g. unlabeled choice
		// bodies c-0, c-1 that are in _container_hash but not _container_map) are found correctly.
		c_hash = _story->find_migration_hash(static_cast<uint32_t>(_ptr - _story->instructions() - 6));
	}
	// if we are not at the start or terminal but we cannot name the current position it is not
	// migratable
	if (c_hash == 0 && _ptr != nullptr && _ptr != _story->instructions()) {
		return false;
	}
	return _output.can_be_migrated() && _stack.can_be_migrated() && _ref_stack.can_be_migrated()
	    && _eval.can_be_migrated() && _tags_begin.can_be_migrated() && _tags.can_be_migrated()
	    && _container.can_be_migrated() && _threads.can_be_migrated() && _choices.can_be_migrated();
}

size_t runner_impl::snap(unsigned char* data, snapper& snapper) const
{
	unsigned char* ptr          = data;
	bool           should_write = data != nullptr;
	std::uintptr_t offset       = _ptr != nullptr ? _ptr - _story->instructions() : 0;
	// This first field stores the hash of the container at the current position,
	// used by migration (story_impl::new_runner_from_snapshot) to navigate to the correct location.
	{
		hash_t container_hash = 0;
		if (_ptr != nullptr && _ptr >= _story->instructions() + 6) {
			// Use find_migration_hash so that named-but-untracked containers (e.g. unlabeled
			// choice bodies c-0, c-1) that live in _container_hash but not _container_map are
			// found via their exact start-offset, not approximated via their tracked parent.
			container_hash
			    = _story->find_migration_hash(static_cast<uint32_t>(_ptr - _story->instructions() - 6));
		}
		ptr = snap_write(ptr, container_hash, should_write);
	}
	ptr    = snap_write(ptr, offset, should_write);
	offset = _backup != nullptr ? _backup - _story->instructions() : 0;
	ptr    = snap_write(ptr, offset, should_write);
	offset = _done != nullptr ? _done - _story->instructions() : 0;
	ptr    = snap_write(ptr, offset, should_write);
	ptr    = snap_write(ptr, _evaluation_mode, should_write);
	ptr    = snap_write(ptr, _string_mode, should_write);
	ptr    = snap_write(ptr, _saved_evaluation_mode, should_write);
	ptr    = snap_write(ptr, _saved, should_write);
	ptr    = snap_write(ptr, _is_falling, should_write);
	ptr += _output.snap(data ? ptr : nullptr, snapper);
	ptr += _stack.snap(data ? ptr : nullptr, snapper);
	ptr += _ref_stack.snap(data ? ptr : nullptr, snapper);
	ptr += _eval.snap(data ? ptr : nullptr, snapper);
	ptr += _tags_begin.snap(data ? ptr : nullptr, snapper);
	ptr += _tags.snap(data ? ptr : nullptr, snapper);
	ptr = snap_write(ptr, _entered_global, should_write);
	ptr = snap_write(ptr, _entered_knot, should_write);
	ptr = snap_write(ptr, get_current_knot(), should_write);
	if (_current_knot_id_backup != ~0U) {
		ptr = snap_write(ptr, _story->container_data(_current_knot_id_backup)._hash, should_write);
	} else {
		hash_t none = 0;
		ptr         = snap_write(ptr, none, should_write);
	}
	ptr += _container.snap(data ? ptr : nullptr, snapper);
	ptr += _threads.snap(data ? ptr : nullptr, snapper);
	ptr = snap_write(ptr, _fallback_choice.has_value(), should_write);
	if (_fallback_choice) {
		ptr += _fallback_choice.value().snap(data ? ptr : nullptr, snapper);
	}
	ptr += _choices.snap(data ? ptr : nullptr, snapper);
	return static_cast<size_t>(ptr - data);
}

const unsigned char* runner_impl::snap_load(const unsigned char* data, loader& loader)
{
	auto           ptr = data;
	std::uintptr_t offset;
	hash_t         current_knot_name;
	// TODO: remove
	ptr              = snap_read(ptr, current_knot_name);
	ptr              = snap_read(ptr, offset);
	_ptr             = offset == 0 ? nullptr : _story->instructions() + offset;
	ptr              = snap_read(ptr, offset);
	_backup          = offset == 0 ? nullptr : _story->instructions() + offset;
	ptr              = snap_read(ptr, offset);
	_done            = offset == 0 ? nullptr : _story->instructions() + offset;
	ptr              = snap_read(ptr, _evaluation_mode);
	ptr              = snap_read(ptr, _string_mode);
	ptr              = snap_read(ptr, _saved_evaluation_mode);
	ptr              = snap_read(ptr, _saved);
	ptr              = snap_read(ptr, _is_falling);
	ptr              = _output.snap_load(ptr, loader);
	ptr              = _stack.snap_load(ptr, loader);
	ptr              = _ref_stack.snap_load(ptr, loader);
	ptr              = _eval.snap_load(ptr, loader);
	ptr              = _tags_begin.snap_load(ptr, loader);
	ptr              = _tags.snap_load(ptr, loader);
	ptr              = snap_read(ptr, _entered_global);
	ptr              = snap_read(ptr, _entered_knot);
	_current_knot_id = ~0U;
	ptr              = snap_read(ptr, current_knot_name);
	if (current_knot_name) {
		ip_t knot_ip = _story->find_offset_for(current_knot_name);
		bool found   = knot_ip != nullptr
		          && _story->find_container_id(
		              static_cast<uint32_t>(knot_ip - _story->instructions()), _current_knot_id
		          );
		inkAssert(found, "Unable to find current knot in migrated story.");
	}
	_current_knot_id_backup = ~0U;
	ptr                     = snap_read(ptr, current_knot_name);
	if (current_knot_name) {
		ip_t knot_ip_backup = _story->find_offset_for(current_knot_name);
		bool found
		    = knot_ip_backup != nullptr
		   && _story->find_container_id(
		       static_cast<uint32_t>(knot_ip_backup - _story->instructions()), _current_knot_id_backup
		   );
		inkAssert(found, "Unable to find current knot backup in migration %u", current_knot_name);
	}
	ptr = _container.snap_load(ptr, loader);
	ptr = _threads.snap_load(ptr, loader);
	bool has_fallback_choice;
	ptr              = snap_read(ptr, has_fallback_choice);
	_fallback_choice = nullopt;
	if (has_fallback_choice) {
		_fallback_choice.emplace();
		ptr                              = _fallback_choice.value().snap_load(ptr, loader);
		_fallback_choice.value()._runner = this;
	}
	ptr = _choices.snap_load(ptr, loader);
	for (size_t i = 0; i < _choices.size(); ++i) {
		_choices[i]._runner = this;
	}
	return ptr;
}

const char* runner_impl::getline_alloc()
{
	advance_line();
	const char* res = _output.get_alloc(_globals->strings(), _globals->lists());
	if (! has_choices() && _fallback_choice) {
		choose(~0U);
	}
	inkAssert(_output.is_empty(), "Output should be empty after getline!");
	return res;
}

bool runner_impl::move_to(hash_t path)
{
	// find the path
	ip_t destination = _story->find_offset_for(path);
	if (destination == nullptr) {
		// TODO: Error state?
		return false;
	}

	// Clear state and move to destination
	reset();
	_ptr                        = _story->instructions();
	const bool record_visits    = false;
	const bool track_knot_visit = false;
	jump(destination, record_visits, track_knot_visit);

	return true;
}

bool runner_impl::migrate_to(const loader& loader, hash_t path)
{
	ip_t destination = _story->find_offset_for(path);
	if (destination == nullptr) {
		return false;
	}
	clear_tags(tags_clear_level::KEEP_NONE);
	fetch_tags(_story->instructions());
	assign_tags({tags_level::GLOBAL});
	if (_current_knot_id != ~0U) {
		ip_t start_of_knot = _story->find_offset_for(_story->container_data(_current_knot_id)._hash);
		fetch_tags(start_of_knot);
		assign_tags({tags_level::KNOT});
		// If the destination is in the recorded current knot
		if (start_of_knot < destination) {
			for (ip_t iter = start_of_knot; iter != destination; iter += 6) {
				if (read<Command>(iter) == Command::DEFINE_TEMP) {
					hash_t temp_name = read<hash_t>(iter + 2);
					if (get_var<runner_impl::Scope::LOCAL>(temp_name) == nullptr) {
						ip_t eval_start = iter - 6;
						inkAssert(
						    read<Command>(eval_start) == Command::END_EVAL,
						    "expected an evaluation segment before defininng a temporary variable"
						);
						while (read<Command>(eval_start) != Command::START_EVAL) {
							eval_start -= 6;
						}
						const bool record_visits    = false;
						const bool track_knot_visit = false;
						jump(eval_start, record_visits, track_knot_visit);
						while (_ptr != iter + 6) {
							step();
						}
					}
				}
			}
		}
	}
	// rebuild container stack using new story offsets.
	// preserve_turns=true keeps the turns-since counters restored from the snapshot intact;
	// without this the visit() call inside jump() would reset them to 0.
	_container.clear();
	_ptr                        = nullptr;
	const bool record_visits    = false;
	const bool track_knot_visit = false;
	const bool preserve_turns   = true;
	jump(destination, record_visits, track_knot_visit, preserve_turns);

	if (loader.old_ref_table
	    && ! _globals->lists().migrate_variables(
	        loader.list_old_new_map, loader.list_list_matches, loader.list_value_matches,
	        *loader.old_ref_table, _stack
	    )) {
		return false;
	}
	return true;
}

void runner_impl::internal_bind(hash_t name, internal::function_base* function)
{
	_functions.add(name, function);
}

runner_impl::change_type runner_impl::detect_change() const
{
	inkAssert(_output.saved(), "Cannot detect changes in non-saved stream.");

	// Check if the old newline is still present (hasn't been glu'd) and
	//  if there is new text (non-whitespace) in the stream since saving
	bool stillHasNewline = _output.ends_with(value_type::newline, _output.save_offset());
	bool hasAddedNewText = _output.text_past_save() || _tags.last_size() < _tags.size();

	// Newline is still there and there's no new text
	if (stillHasNewline && ! hasAddedNewText) {
		return change_type::no_change;
	}

	// If the newline is gone, we got glue'd. Continue as if we never had that newline
	if (! stillHasNewline) {
		return change_type::newline_removed;
	}

	// If there's new text content, we went too far
	if (hasAddedNewText) {
		return change_type::extended_past_newline;
	}
	inkFail("Invalid change detction. Never should be here!");
	return change_type::no_change;
}

bool runner_impl::line_step()
{
	// Track if added tags are global ones
	if (_ptr == _story->instructions()) {

		// Step the interpreter until we've parsed all tags for the line
		_entered_global  = true;
		_current_knot_id = ~0U;
		_entered_knot    = false;
	}
	// Step the interpreter
	// Copy global tags to the first line
	size_t o_size = _output.filled();
	step();
	if ((o_size < _output.filled() && _output.find_first_of(value_type::marker) == _output.npos
	     && ! _evaluation_mode && ! _saved)
	    || (_entered_knot && _entered_global)) {
		if (_entered_global) {
			assign_tags({tags_level::LINE, tags_level::GLOBAL});
			_entered_global = false;
		} else if (_entered_knot) {
			if (has_knot_tags()) {
				clear_tags(tags_clear_level::KEEP_GLOBAL_AND_UNKNOWN
				); // clear knot tags since whe are entering another knot
			}

			// Next tags are always added to the line
			assign_tags({tags_level::LINE, tags_level::KNOT});

			// Unless we are out of content, we are going to try
			//  to continue a little further. This is to check for
			//  glue (which means there is potentially more content
			//  in this line) OR for non-text content such as choices.
			// Save a snapshot
			_entered_knot = false;
		}
	}

	// If we're not within string evaluation
	if (_output.find_first_of(value_type::marker) == _output.npos) {

		// Haven't added more text


		// If we have a saved state after a previous newline
		// don't do this if we behind choice
		if (_saved && ! has_choices() && ! _fallback_choice) {
			// Check for changes in the output stream
			switch (detect_change()) {
				case change_type::extended_past_newline:
					// We've gone too far. Restore to before we moved past the newline and return that we are
					// done
					restore();
					assign_tags({tags_level::LINE});
					return true;
				case change_type::newline_removed:
					// Newline was removed. Proceed as if we never hit it
					forget();
					break;
				case change_type::no_change: break;
			}
		}

		// If we're on a newline
		if (_output.ends_with(value_type::newline)) {
			// Unless we are out of content, we are going to try
			// to continue a little further. This is to check for
			// glue (which means there is potentially more content
			// in this line) OR for non-text content such as choices.
			if (_ptr != nullptr) {
				// Save a snapshot of the current runtime state so we
				// can return here if we end up hitting a new line
				if (! _saved) {
					assign_tags({tags_level::LINE});
					save();
				}
			}
			// Otherwise, make sure we don't have any snapshots hanging around
			// expect we are in choice handleing
			else if (! has_choices() && ! _fallback_choice) {
				forget();
			} else {
				_output.forget();
			}
		}
	}

	return false;
}

void runner_impl::step()
{
#ifdef INK_ENABLE_EXCEPTIONS
	try {
#endif
		inkAssert(_ptr != nullptr, "Can not step! Do not have a valid pointer");

		// Load current command
		Command     cmd  = read<Command>();
		CommandFlag flag = read<CommandFlag>();

#ifdef INK_ENABLE_STL
		if (_debug_stream != nullptr) {
			*_debug_stream << "cmd " << static_cast<int>(cmd) << " flags " << flag << " ";
		}
#endif

		// If we're falling and we hit a non-fallthrough command, stop the fall.
		if (_is_falling
		    && ! (
		        (cmd == Command::DIVERT && flag & CommandFlag::DIVERT_IS_FALLTHROUGH)
		        || cmd == Command::END_CONTAINER_MARKER
		    )) {
			_is_falling = false;
			set_done_ptr(nullptr);
		}
		if (cmd >= Command::OP_BEGIN && cmd < Command::OP_END) {
			read<uint32_t>();
			_operations(cmd, _eval);
		} else {
			switch (cmd) {
					// == Value Commands ==
				case Command::STR: {
					const char* str = read<const char*>();

#ifdef INK_ENABLE_STL
					if (_debug_stream != nullptr) {
						*_debug_stream << "str \"" << str << "\"";
					}
#endif

					if (_evaluation_mode) {
						_eval.push(value{}.set<value_type::string>(str));
					} else {
						_output << value{}.set<value_type::string>(str);
					}
				} break;
				case Command::INT: {
					int val = read<int>();

#ifdef INK_ENABLE_STL
					if (_debug_stream != nullptr) {
						*_debug_stream << "int " << val;
					}
#endif

					if (_evaluation_mode) {
						_eval.push(value{}.set<value_type::int32>(static_cast<int32_t>(val)));
					}
					// TEST-CASE B006 don't print integers
				} break;
				case Command::BOOL: {
					bool val = read<int>() ? true : false;

#ifdef INK_ENABLE_STL
					if (_debug_stream != nullptr) {
						*_debug_stream << "bool " << (val ? "true" : "false");
					}
#endif

					if (_evaluation_mode) {
						_eval.push(value{}.set<value_type::boolean>(val));
					} else {
						_output << value{}.set<value_type::boolean>(val);
					}
				} break;
				case Command::FLOAT: {
					float val = read<float>();

#ifdef INK_ENABLE_STL
					if (_debug_stream != nullptr) {
						*_debug_stream << "float " << val;
					}
#endif

					if (_evaluation_mode) {
						_eval.push(value{}.set<value_type::float32>(val));
					}
					// TEST-CASE B006 don't print floats
				} break;
				case Command::VALUE_POINTER: {
					hash_t val = read<hash_t>();

#ifdef INK_ENABLE_STL
					if (_debug_stream != nullptr) {
						*_debug_stream << "value_pointer ";
						write_hash(*_debug_stream, val);
					}
#endif

					if (_evaluation_mode) {
						_eval.push(value{}.set<value_type::value_pointer>(val, static_cast<char>(flag) - 1));
					} else {
						inkFail("never conciderd what should happend here! (value pointer print)");
					}
				} break;
				case Command::LIST: {
					list_table::list list(read<int>());

#ifdef INK_ENABLE_STL
					if (_debug_stream != nullptr) {
						*_debug_stream << "list " << list.lid;
					}
#endif

					if (_evaluation_mode) {
						_eval.push(value{}.set<value_type::list>(list));
					} else {
						char* str = _globals->strings().create(_globals->lists().stringLen(list) + 1);
						_globals->lists().toString(str, list)[0] = 0;
						_output << value{}.set<value_type::string>(str);
					}
				} break;
				case Command::DIVERT_VAL: {
					inkAssert(_evaluation_mode, "Can not push divert value into the output stream!");

					// Push the divert target onto the stack
					uint32_t target = read<uint32_t>();
					_eval.push(value{}.set<value_type::divert>(target));
				} break;
				case Command::NEWLINE: {
					read<uint32_t>();
					if (_evaluation_mode) {
						_eval.push(values::newline);
					} else {
						close_dangling_tag();
						if (! _output.ends_with(value_type::newline)) {
							_output << values::newline;
						}
					}
				} break;
				case Command::GLUE: {
					read<uint32_t>();
					if (_evaluation_mode) {
						_eval.push(values::glue);
					} else {
						_output << values::glue;
					}
				} break;
				case Command::VOID: {
					read<uint32_t>();
					if (_evaluation_mode) {
						_eval.push(values::null); // TODO: void type?
					}
				} break;

				// == Divert commands
				case Command::DIVERT: {
					// Find divert address
					uint32_t target = read<uint32_t>();

#ifdef INK_ENABLE_STL
					if (_debug_stream != nullptr) {
						*_debug_stream << "target " << target;
					}
#endif

					// Check for condition
					if (flag & CommandFlag::DIVERT_HAS_CONDITION && ! _eval.pop().truthy(_globals->lists())) {
						break;
					}

					// SPECIAL: Fallthrough divert. We're starting to fall out of containers
					if (flag & CommandFlag::DIVERT_IS_FALLTHROUGH && ! _is_falling) {
						// Record the position of the instruction pointer at the first fallthrough.
						//  We'll use this if we run out of content and hit an implied "done" to restore
						//  our position when a choice is chosen. See ::choose
						// Only update if not already set: after choices are presented, subsequent
						// fallthrough diverts at the root level (between named knots) must not
						// overwrite the valid done pointer we already recorded.
						if (_done == nullptr) {
							set_done_ptr(_ptr);
						}
						_is_falling = true;
					}

					// If we're falling out of the story, then we're hitting an implied done
					if (_is_falling && _story->instructions() + target == _story->end()) {
						// Wait! We may be returning from a function!
						frame_type type;
						if (_stack.has_frame(&type)
						    && type == frame_type::function) // implicit return is only for functions
						{
							// push null and return
							_eval.push(values::null);

							// HACK
							_ptr += sizeof(Command) + sizeof(CommandFlag);
							execute_return();
						} else {
							on_done(false);
						}
						break;
					}

					// Do the jump
					inkAssert(
					    _story->instructions() + target < _story->end(), "Diverting past end of story data!"
					);
					const bool record_visits    = true;
					const bool track_knot_visit = ! (flag & CommandFlag::DIVERT_HAS_CONDITION);
					jump(_story->instructions() + target, record_visits, track_knot_visit);
				} break;
				case Command::DIVERT_TO_VARIABLE: {
					// Get variable value
					hash_t variable = read<hash_t>();

#ifdef INK_ENABLE_STL
					if (_debug_stream != nullptr) {
						*_debug_stream << "variable ";
						write_hash(*_debug_stream, variable);
					}
#endif

					// Check for condition
					if (flag & CommandFlag::DIVERT_HAS_CONDITION && ! _eval.pop().truthy(_globals->lists())) {
						break;
					}

					const value* val = get_var(variable);
					inkAssert(val, "Jump destiniation needs to be defined!");

					// Move to location
					const bool record_visits    = true;
					const bool track_knot_visit = ! (flag & CommandFlag::DIVERT_HAS_CONDITION);
					jump(
					    _story->instructions() + val->get<value_type::divert>(), record_visits,
					    track_knot_visit
					);
					inkAssert(_ptr < _story->end(), "Diverted past end of story data!");
				} break;

				// == Terminal commands
				case Command::DONE:
					read<uint32_t>();
					on_done(true);
					break;

				case Command::END:
					read<uint32_t>();
					close_dangling_tag();
					_ptr = nullptr;
					break;

				// == Tunneling
				case Command::TUNNEL: {
					uint32_t target;
					// Find divert address
					if (flag & CommandFlag::TUNNEL_TO_VARIABLE) {
						hash_t       var_name = read<hash_t>();
						const value* val      = get_var(var_name);
						inkAssert(val != nullptr, "Variable containing tunnel target could not be found!");
						target = val->get<value_type::divert>();
					} else {
						target = read<uint32_t>();
					}

#ifdef INK_ENABLE_STL
					if (_debug_stream != nullptr) {
						*_debug_stream << "target " << target;
					}
#endif

					start_frame<frame_type::tunnel>(target);
				} break;
				case Command::FUNCTION: {
					uint32_t target;
					// Find divert address
					if (flag & CommandFlag::FUNCTION_TO_VARIABLE) {
						hash_t       var_name = read<hash_t>();
						const value* val      = get_var(var_name);
						inkAssert(val != nullptr, "Varibale containing function could not be found!");
						target = val->get<value_type::divert>();
					} else {
						target = read<uint32_t>();
					}

#ifdef INK_ENABLE_STL
					if (_debug_stream != nullptr) {
						*_debug_stream << "target " << target;
					}
#endif

					if (! (flag & CommandFlag::FALLBACK_FUNCTION)) {
						start_frame<frame_type::function>(target);
					} else {
						inkAssert(! _eval.is_empty(), "fallback function but no function call before?");
						if (_eval.top_value().type() == value_type::ex_fn_not_found) {
							_eval.pop();
							inkAssert(
							    target != 0,
							    "Exetrnal function was not binded, and no fallback function provided!"
							);
							start_frame<frame_type::function>(target);
						}
					}
				} break;
				case Command::TUNNEL_RETURN:
				case Command::FUNCTION_RETURN: {
					read<uint32_t>();
					execute_return();
				} break;

				case Command::THREAD: {
					read<uint32_t>();
					// Push a thread frame so we can return easily
					// TODO We push ahead of a single divert. Is that correct in all cases....?????
					auto returnTo = _ptr + CommandSize<uint32_t>;
					_stack.push_frame<frame_type::thread>(
					    static_cast<offset_t>(returnTo - _story->instructions()), _evaluation_mode
					);
					_ref_stack.push_frame<frame_type::thread>(
					    static_cast<offset_t>(returnTo - _story->instructions()), _evaluation_mode
					);

					// Fork a new thread on the callstack
					thread_t thread = _stack.fork_thread();
					{
						thread_t t = _ref_stack.fork_thread();
						inkAssert(t == thread, "ref_stack and stack should be in sync!");
					}

#ifdef INK_ENABLE_STL
					if (_debug_stream != nullptr) {
						*_debug_stream << "thread " << thread;
					}
#endif

					// Push that thread onto our thread stack
					_threads.push(thread);
				} break;

				// == set temporärie variable
				case Command::DEFINE_TEMP: {
					hash_t variableName = read<hash_t>();
					bool   is_redef     = flag & CommandFlag::ASSIGNMENT_IS_REDEFINE;

#ifdef INK_ENABLE_STL
					if (_debug_stream != nullptr) {
						*_debug_stream << "variable_name ";
						write_hash(*_debug_stream, variableName);
						*_debug_stream << " is_redef " << (is_redef ? "yes" : "no");
					}
#endif

					// Get the top value and put it into the variable
					value v = _eval.pop();
					set_var<Scope::LOCAL>(variableName, v, is_redef);
				} break;

				case Command::SET_VARIABLE: {
					hash_t variableName = read<hash_t>();

					// Check if it's a redefinition (not yet used, seems important for pointers later?)
					bool is_redef = flag & CommandFlag::ASSIGNMENT_IS_REDEFINE;

					// If not, we're setting a global (temporary variables are explicitely defined as such,
					//  where globals are defined using SET_VARIABLE).
					value val = _eval.pop();

#ifdef INK_ENABLE_STL
					if (_debug_stream != nullptr) {
						*_debug_stream << "variable_name ";
						write_hash(*_debug_stream, variableName);
						*_debug_stream << " is_redef " << (is_redef ? "yes" : "no");
					}
#endif

					if (is_redef) {
						set_var(variableName, val, is_redef);
					} else {
						set_var<Scope::GLOBAL>(variableName, val, is_redef);
					}
				} break;

				// == Function calls
				case Command::CALL_EXTERNAL: {
					// Read function name
					hash_t functionName = read<hash_t>();

					// Interpret flag as argument count
					int numArguments = static_cast<int>(flag);

#ifdef INK_ENABLE_STL
					if (_debug_stream != nullptr) {
						*_debug_stream << "function_name ";
						write_hash(*_debug_stream, functionName);
						*_debug_stream << " numArguments " << numArguments;
					}
#endif

					// find and execute. will automatically push a valid if applicable
					auto* fn = _functions.find(functionName);
					if (fn == nullptr) {
						_eval.push(values::ex_fn_not_found);
					} else if (_output.saved()
					           && _output.ends_with(value_type::newline, _output.save_offset())
					           && ! fn->lookaheadSafe()) {
						// TODO: seperate token?
						_output.append(values::null);
					} else {
						fn->call(&_eval, numArguments, _globals->strings(), _globals->lists());
					}
				} break;

				// == Evaluation stack
				case Command::START_EVAL:
					read<uint32_t>();
					_evaluation_mode = true;
					break;
				case Command::END_EVAL:
					read<uint32_t>();
					_evaluation_mode = false;

					// Assert stack is empty? Is that necessary?
					break;
				case Command::OUTPUT: {
					read<uint32_t>();
					value v = _eval.pop();
					_output << v;
				} break;
				case Command::POP:
					read<uint32_t>();
					_eval.pop();
					break;
				case Command::DUPLICATE:
					read<uint32_t>();
					_eval.push(_eval.top_value());
					break;
				case Command::PUSH_VARIABLE_VALUE: {
					// Try to find in local stack
					hash_t       variableName = read<hash_t>();
					const value* val          = get_var(variableName);

#ifdef INK_ENABLE_STL
					if (_debug_stream != nullptr) {
						*_debug_stream << "variable_name ";
						write_hash(*_debug_stream, variableName);
						*_debug_stream << " val \"" << val << "\"";
					}
#endif

					inkAssert(val != nullptr, "Could not find variable!");
					_eval.push(*val);
					break;
				}
				case Command::START_STR: {
					read<uint32_t>();
					inkAssert(_evaluation_mode, "Can not enter string mode while not in evaluation mode!");
					_string_mode     = true;
					_evaluation_mode = false;
					_output << values::marker;
				} break;
				case Command::END_STR: {
					read<uint32_t>();
					// TODO: Assert we really had a marker on there?
					inkAssert(! _evaluation_mode, "Must be in evaluation mode");
					_string_mode     = false;
					_evaluation_mode = true;

					// Load value from output stream
					// Push onto stack
					_output.commit_marker_extraction();
					_eval.push(value{}.set<value_type::string>(
					    _output.get_alloc<false>(_globals->strings(), _globals->lists())
					));
				} break;

				// == Tag commands
				case Command::START_TAG: {
					read<uint32_t>();
					_output << values::marker_start_tag;
				} break;


				case Command::END_TAG: {
					read<uint32_t>();
					// we can reach a END_TAG without an START_TAG
					close_dangling_tag();
				} break;

				// == Choice commands
				case Command::CHOICE: {
					// Read path
					uint32_t path = read<uint32_t>();

#ifdef INK_ENABLE_STL
					if (_debug_stream != nullptr) {
						*_debug_stream << "path " << path;
					}
#endif

					// If we're a once only choice, make sure our destination hasn't
					//  been visited
					if (flag & CommandFlag::CHOICE_IS_ONCE_ONLY) {
						// Need to convert offset to container index
						container_t destination = ~0U;
						if (_story->find_container_id(path, destination)) {
							// Ignore the choice if we've visited the destination before
							if (_globals->visits(destination) > 0) {
								break;
							}
						} else {
							inkAssert(false, "Destination for choice block does not have counting flags.");
						}
					}

					// Choice is conditional
					if (flag & CommandFlag::CHOICE_HAS_CONDITION) {
						// Only show if the top of the eval stack is 'truthy'
						if (! _eval.pop().truthy(_globals->lists())) {
							break;
						}
					}

					// Use a marker to start compiling the choice text
					_output << values::marker;
					value stack[2];
					int   sc = 0;

					if (flag & CommandFlag::CHOICE_HAS_START_CONTENT) {
						stack[sc++] = _eval.pop();
					}
					if (flag & CommandFlag::CHOICE_HAS_CHOICE_ONLY_CONTENT) {
						stack[sc++] = _eval.pop();
					}
					for (; sc; --sc) {
						_output << stack[sc - 1];
					}

					// Fetch tags related to the current choice

					size_t tags_start = _tags_begin[static_cast<int>(tags_level::CHOICE) + 1];
					assign_tags({tags_level::CHOICE});
					size_t tags_end = _tags_begin[static_cast<int>(tags_level::CHOICE) + 1];

					// Create choice and record it
					choice* current_choice = nullptr;
					if (flag & CommandFlag::CHOICE_IS_INVISIBLE_DEFAULT) {
						_fallback_choice.emplace();
						current_choice = &_fallback_choice.value();
					} else {
						current_choice = &add_choice();
					}

					// Capture local variables in a new scope. To avoid side effects from other choices.
					thread_t scope_thread = _stack.fork_scope();
					{
						thread_t t = _ref_stack.fork_scope();
						inkAssert(t == scope_thread, "ref_stack and stack should be in sync!");
					}
					_stack.complete_thread(scope_thread);
					_ref_stack.complete_thread(scope_thread);

					current_choice->setup(
					    _output, _globals->strings(), _globals->lists(), _choices.size() - 1, path,
					    current_thread(), scope_thread, *this, tags_start, tags_end
					);
					// save stack at last choice
					if (_saved) {
						forget();
					}
					save();
				} break;
				case Command::START_CONTAINER_MARKER: {
					// Keep track of current container
					auto index = read<uint32_t>();
					// offset points to command, command has size 6
					_container.push(index);

					// Increment visit count
					if (uint8_t(flag)
					    & (uint8_t(CommandFlag::CONTAINER_MARKER_TRACK_VISITS)
					       | uint8_t(CommandFlag::CONTAINER_MARKER_TRACK_TURNS))) {
						_globals->visit(index);
					}
					if (flag & CommandFlag::CONTAINER_MARKER_IS_KNOT) {
						_current_knot_id = index;
						_entered_knot    = true;
					}

				} break;
				case Command::END_CONTAINER_MARKER: {
					container_t index = read<container_t>();
					inkAssert(_container.top() == index, "Leaving container we are not in!");

					// Move up out of the current container
					_container.pop();

					// SPECIAL: If we've popped all containers, then there's an implied
					// 'done' command or return
					if (_container.empty()) {
						_is_falling = false;

						frame_type type;
						if (_stack.has_frame(&type)
						    && type == frame_type::function) // implicit return is only for functions
						{
							// push null and return
							_eval.push(values::null);

							// HACK
							_ptr += sizeof(Command) + sizeof(CommandFlag);
							execute_return();
						} else if (! _threads.empty()) {
							// a choice was found in a thread, note done position for to continue later
							on_done(true);
						} else if (_ptr == _story->end()) { // check needed, because it colud exist an unnamed
							                                  // toplevel container (empty named container stack
							                                  // != empty container stack)
							on_done(true);
						}
					}
				} break;
				case Command::VISIT: {
					read<uint32_t>();
					// Push the visit count for the current container to the top
					//  is 0-indexed for some reason. idk why but this is what ink expects
					_eval.push(value{}.set<value_type::int32>(
					    static_cast<int32_t>(_globals->visits(_container.top()) - 1)
					));
				} break;
				case Command::TURN: {
					read<uint32_t>();
					_eval.push(value{}.set<value_type::int32>(static_cast<int32_t>(_globals->turns())));
				} break;
				case Command::SEQUENCE: {
					read<uint32_t>();
					const int32_t length = _eval.pop().get<value_type::int32>();
					// how often this sequence was visited before (0 on the first visit)
					const int32_t count  = _eval.pop().get<value_type::int32>();
					inkAssert(length > 0 && count >= 0, "Invalid shuffle sequence arguments!");
					// Every pass through the sequence shows each element once, in a random order.
					// The permutation of a pass is recreated on each visit from a seed that only depends on
					// the story seed, the sequence and the pass, so it does not need to be stored.
					const uint32_t n             = static_cast<uint32_t>(length);
					const uint32_t pass          = static_cast<uint32_t>(count) / n;
					const uint32_t pos           = static_cast<uint32_t>(count) % n;
					const hash_t   sequence_hash = _story->container_data(_container.top())._hash;
					const uint32_t seed = mix_bits(mix_bits(_globals->story_seed() ^ sequence_hash) + pass);
					_eval.push(
					    value{}.set<value_type::int32>(static_cast<int32_t>(shuffled_index(seed, n, pos)))
					);
				} break;
				case Command::SEED: {
					read<uint32_t>();
					int32_t seed = _eval.pop().get<value_type::int32>();
					set_rng_seed(static_cast<uint32_t>(seed));

#ifdef INK_ENABLE_STL
					if (_debug_stream != nullptr) {
						*_debug_stream << "seed " << seed;
					}
#endif

					_eval.push(values::null);
				} break;

				case Command::READ_COUNT: {
					// Get container index
					container_t container = read<container_t>();

					// Push the read count for the requested container index
					_eval.push(value{}.set<value_type::int32>(static_cast<int32_t>(_globals->visits(container)
					)));
				} break;
				case Command::TAG: {
					inkFail("Command::TAG is Deprecated!");
					read<uint32_t>();
					add_tag(read<const char*>(), tags_level::UNKNOWN);
				} break;
				default: inkAssert(false, "Unrecognized command!"); break;
			}
		}

#ifdef INK_ENABLE_STL
		if (_debug_stream != nullptr) {
			*_debug_stream << std::endl;
		}
#endif
#ifdef INK_ENABLE_EXCEPTIONS
	} catch (...) {
		// Reset our whole state as it's probably corrupt
		reset();
		throw;
	}
#endif
}

void runner_impl::on_done(bool setDone)
{
	close_dangling_tag();

	// If we're in a thread
	if (! _threads.empty()) {
		// Get the thread ID of the current thread
		thread_t completedThreadId = _threads.pop();

		// Record where this thread ends. This allowes to continue from any choice.
		if (setDone) {
			_threads.set(completedThreadId, _ptr);
		}

		// Push in a complete marker
		_stack.complete_thread(completedThreadId);
		_ref_stack.complete_thread(completedThreadId);

		// Go to where the thread started
		frame_type type = execute_return();
		inkAssert(
		    type == frame_type::thread,
		    "Expected thread frame marker to hold return to value but none found..."
		);
		// if thread ends, move stave point with, else the thread end marker is missing
		// and we can't collect the other threads
		if (_saved) {
			forget();
			save();
		}
	} else {
		if (setDone) {
			set_done_ptr(_ptr);
		}
		_ptr = nullptr;
	}
}

void runner_impl::set_done_ptr(ip_t ptr)
{
	thread_t curr = current_thread();
	if (curr == ~0U) {
		_done = ptr;
	} else {
		_threads.set(curr, ptr);
	}
}

void runner_impl::reset()
{
	_eval.clear();
	_output.clear();
	_stack.clear();
	_ref_stack.clear();
	_threads.clear();
	_evaluation_mode = false;
	_saved           = false;
	_choices.clear();
	_ptr  = nullptr;
	_done = nullptr;
	_container.clear();
}

void runner_impl::mark_used(string_table& strings, list_table& lists) const
{
	// Find strings in output and stacks
	_output.mark_used(strings, lists);
	_stack.mark_used(strings, lists);
	// ref_stack has no strings and lists!
	_eval.mark_used(strings, lists);

	// Take into account tags
	for (size_t i = 0; i < _tags.size(); ++i) {
		strings.mark_used(_tags[i]);
	}
	// Take into account choice text
	for (size_t i = 0; i < _choices.size(); i++) {
		strings.mark_used(_choices[i]._text);
	}
}

void runner_impl::save()
{
	inkAssert(! _saved, "Runner state already saved");

	_saved = true;
	_output.save();
	_stack.save();
	_ref_stack.save();
	_backup = _ptr;
	_container.save();
	_globals->save();
	_eval.save();
	_threads.save();
	_choices.save();
	_tags.save();
	_tags_begin.save();
	_saved_evaluation_mode  = _evaluation_mode;
	_current_knot_id_backup = _current_knot_id;

	// Not doing this anymore. There can be lingering stack entries from function returns
	// inkAssert(_eval.is_empty(), "Can not save interpreter state while eval stack is not empty");
}

void runner_impl::restore()
{
	inkAssert(_saved, "Can't restore. No runner state saved.");
	// the output can be restored without the rest
	if (_output.saved()) {
		_output.restore();
	}
	_stack.restore();
	_ref_stack.restore();
	_ptr = _backup;
	_container.restore();
	_globals->restore();
	_eval.restore();
	_threads.restore();
	_choices.restore();
	_tags.restore();
	_tags_begin.restore();
	_evaluation_mode        = _saved_evaluation_mode;
	_current_knot_id        = _current_knot_id_backup;
	_current_knot_id_backup = ~0U;
	// Not doing this anymore. There can be lingering stack entries from function returns
	// inkAssert(_eval.is_empty(), "Can not save interpreter state while eval stack is not empty");

	_saved = false;
}

void runner_impl::forget()
{
	// Do nothing if we haven't saved
	if (! _saved) {
		return;
	}

	_output.forget();
	_stack.forget();
	_ref_stack.forget();
	_container.forget();
	_globals->forget();
	_eval.forget();
	_threads.forget();
	_choices.forgett();
	_tags.forgett();
	_tags_begin.forget();
	_current_knot_id_backup = ~0U;
	// Nothing to do for eval stack. It should just stay as it is

	_saved = false;
}

#ifdef INK_ENABLE_STL
std::ostream& operator<<(std::ostream& out, runner_impl& in)
{
	in.getline(out);
	return out;
}
#endif

config::statistics::runner runner_impl::statistics() const
{
	return {_threads.statistics(), _eval.statistics(),   _container.statistics(),
	        _tags.statistics(),    _stack.statistics(),  _ref_stack.statistics(),
	        _output.statistics(),  _choices.statistics()};
}

} // namespace ink::runtime::internal
