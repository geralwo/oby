#!/bin/bash

set -euo pipefail

# A glob that matches nothing expands to nothing, so the loops below need no
# per-file existence tests.
shopt -s nullglob

PRELUDE_DIR="src/prelude"

# Link the foreign-call engine into both executables; consumers need no libffi DLL.
# Override LIBFFI_CFLAGS/LIBFFI_LIBS for cross builds and custom installations.
LIBFFI_CFLAGS="${LIBFFI_CFLAGS:-$(pkg-config --cflags libffi)}"
LIBFFI_LIBS="${LIBFFI_LIBS:-$(gcc -print-file-name=libffi.a)}"
if [ ! -f "$LIBFFI_LIBS" ] && [ "${LIBFFI_LIBS#-}" = "$LIBFFI_LIBS" ]; then
    echo "error: static libffi not found: $LIBFFI_LIBS (install libffi-dev or set LIBFFI_LIBS)" >&2
    exit 1
fi
LDFLAGS="$LIBFFI_LIBS -ldl"

CFLAGS="$LIBFFI_CFLAGS -std=c17 -Wall -Wextra -Werror -pedantic -Iinclude -Ivendor -O2 -fwrapv -pthread -DOBY_PRELUDE_DIR=\"$PRELUDE_DIR\""

BINARY_NAME="oby"
BUILD_DIR="build"
OBJ_DIR="$BUILD_DIR/obj"
RESULT_DIR="$BUILD_DIR/test-results"
SRC_FILE=".sources"
BINARY_ARGS=""
EMBED_GEN="tools/embed_gen.c"
EMBED_SRC="$BUILD_DIR/prelude_embed.c"
EMBED_OBJ="$OBJ_DIR/prelude_embed.o"
RUNNER_EMBED_SRC="$BUILD_DIR/runner_embed.c"
RUNNER_EMBED_OBJ="$OBJ_DIR/runner_embed.o"
RUNNER_EMBED_GEN="tools/runner_embed_gen.c"

# How many compile/test jobs run at once. Override with JOBS=n.
JOBS="${JOBS:-$(nproc 2>/dev/null || getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}"

# Test counters, reset by _run_tests and updated by the test runners.
PASS=0
FAIL=0

# Set by _build_objects when it compiled anything.
REBUILT=0

# File mtimes in milliseconds since the epoch, filled by _harvest_mtimes.
declare -A MTIME=()

# Newest mtime among the sources and headers, also from _harvest_mtimes.
NEWEST_DEP=0

# Object path for a source file. The tree is mirrored under build/obj/ so two
# sources with the same basename can never share an object.
function _obj_for()
{
	if [ "$1" = "$EMBED_SRC" ]; then
		echo "$EMBED_OBJ"
    elif [ "$1" = "$RUNNER_EMBED_SRC" ]; then
        echo "$RUNNER_EMBED_OBJ"
	else
		echo "$OBJ_DIR/${1%.c}.o"
	fi
}

# Harvest the mtimes of every source, header, tool, object and binary into
# MTIME, in one find pass. Staleness checks are then pure bash arithmetic: a
# stat per file through the shell costs more than the whole check on a slow
# filesystem. NEWEST_DEP is the newest source or header, which lets _stale
# skip reading the -MMD file when nothing can be newer than the object.
function _harvest_mtimes()
{
	local line
	local t
	local p

	MTIME=()
	NEWEST_DEP=0
	while IFS= read -r line; do
		t="${line%% *}"
		p="${line#* }"
		t="${t/./}"
		t="${t:0:13}"
		MTIME["$p"]="$t"
		case "$p" in
		src/*|include/*|vendor/*)
			if [ "$t" -gt "$NEWEST_DEP" ]; then NEWEST_DEP="$t"; fi
			;;
		esac
	done < <({
		find src include vendor tools tests build/obj -type f -printf '%T@ %p\n'
		find build -maxdepth 1 -type f -printf '%T@ %p\n'
	} 2>/dev/null)
}

# True when the object is missing, or older than its source or any header the
# last compile recorded. The -MMD file is parsed in pure bash.
function _stale()
{
	local src="$1"
	local obj="$2"
	local dep="$3"
	local obj_t
	local line
	local d

	obj_t="${MTIME[$obj]:-}"
	if [ -z "$obj_t" ]; then return 0; fi
	if [ -z "${MTIME[$src]:-}" ]; then return 0; fi
	if [ "${MTIME[$src]}" -gt "$obj_t" ]; then return 0; fi
	# No source or header is newer than the object: nothing to look up.
	if [ "$obj_t" -ge "$NEWEST_DEP" ]; then return 1; fi
	if [ -z "${MTIME[$dep]:-}" ]; then return 0; fi
	while IFS= read -r line; do
		line="${line//\\/}"
		line="${line#*:}"
		for d in $line; do
			if [ "${MTIME[$d]:-0}" -gt "$obj_t" ]; then return 0; fi
		done
	done < "$dep"
	return 1
}

# True when any of the given files is newer than the reference file.
function _newer_than()
{
	local ref="$1"
	local ref_t
	local f

	shift
	ref_t="${MTIME[$ref]:-}"
	if [ -z "$ref_t" ]; then return 0; fi
	for f in "$@"; do
		if [ "${MTIME[$f]:-0}" -gt "$ref_t" ]; then return 0; fi
	done
	return 1
}

# Compile one source into its object. Output is captured and shown only on
# failure, so parallel jobs do not interleave their diagnostics.
function _compile()
{
	local src="$1"
	local obj="$2"
	local log

	log="$(mktemp)"
	mkdir -p "$(dirname "$obj")"
	if gcc $CFLAGS -MMD -MP -c "$src" -o "$obj" >"$log" 2>&1; then
		rm -f "$log"
		return 0
	fi
	echo "  FAIL $src"
	sed 's/^/        /' "$log"
	rm -f "$log" "$obj"
	return 1
}

# Run the given commands in parallel, at most $JOBS at a time. Returns
# non-zero when any of them failed.
function _pool()
{
	local -a pids=()
	local cmd
	local p
	local failed=0

	for cmd in "$@"; do
		eval "$cmd" &
		pids+=("$!")
		if [ "${#pids[@]}" -ge "$JOBS" ]; then
			wait "${pids[0]}" || failed=1
			pids=("${pids[@]:1}")
		fi
	done
	for p in "${pids[@]}"; do
		wait "$p" || failed=1
	done
	return "$failed"
}

# Compile every given source whose object is stale, in parallel.
function _build_objects()
{
	local -a jobs=()
	local src
	local obj
	local dep

	for src in "$@"; do
		obj="$(_obj_for "$src")"
		dep="${obj%.o}.d"
		if _stale "$src" "$obj" "$dep"; then
			jobs+=("_compile '$src' '$obj'")
		fi
	done
	if [ "${#jobs[@]}" -eq 0 ]; then
		return 0
	fi
	REBUILT=1
	_pool "${jobs[@]}"
}

# Bake the prelude into a C table so the compiler carries it inside the binary
# and finds it from any working directory (see include/core/embed.h). The table
# is regenerated only when a prelude file is newer.
function _build_embed()
{
	local -a files=("$PRELUDE_DIR"/*.oby)
	local f

	if [ ! -f "$BUILD_DIR/embed_gen" ] || [ "$EMBED_GEN" -nt "$BUILD_DIR/embed_gen" ]; then
		gcc $CFLAGS "$EMBED_GEN" -o "$BUILD_DIR/embed_gen"
	fi
	if [ ! -f "$EMBED_SRC" ]; then
		"$BUILD_DIR/embed_gen" "$PRELUDE_DIR" "$EMBED_SRC" "${files[@]}"
		return
	fi
	for f in "${files[@]}"; do
		if [ "$f" -nt "$EMBED_SRC" ]; then
			"$BUILD_DIR/embed_gen" "$PRELUDE_DIR" "$EMBED_SRC" "${files[@]}"
			return
		fi
	done
}

# Link the runtime-only distribution from an explicit, independently buildable list.
function _build_runner()
{
    local -a sources=() objects=()
    local source
    local previous_rebuilt="$REBUILT"
    REBUILT=0
    while IFS= read -r source; do
        if [ -n "$source" ]; then sources+=("$source"); fi
    done < .runtime-sources
    _build_objects "${sources[@]}"
    for source in "${sources[@]}"; do objects+=("$(_obj_for "$source")"); done
    if [ "$REBUILT" = "0" ] && [ -f "$BUILD_DIR/oby-run" ] &&
        ! _newer_than "$BUILD_DIR/oby-run" "${objects[@]}"; then
        REBUILT="$previous_rebuilt"
        return 0
    fi
    gcc $CFLAGS "${objects[@]}" $LDFLAGS -o "$BUILD_DIR/oby-run"
    REBUILT=1
}

function _build_runner_embed()
{
    local regenerated=0
    if [ ! -f "$BUILD_DIR/runner_embed_gen" ] || [ "$RUNNER_EMBED_GEN" -nt "$BUILD_DIR/runner_embed_gen" ]; then
        gcc $CFLAGS "$RUNNER_EMBED_GEN" -o "$BUILD_DIR/runner_embed_gen"
    fi
    if [ ! -f "$RUNNER_EMBED_SRC" ] || [ "$BUILD_DIR/oby-run" -nt "$RUNNER_EMBED_SRC" ] ||
        [ "$BUILD_DIR/runner_embed_gen" -nt "$RUNNER_EMBED_SRC" ]; then
        "$BUILD_DIR/runner_embed_gen" "$BUILD_DIR/oby-run" "$RUNNER_EMBED_SRC"
        regenerated=1
    fi
    if [ "$regenerated" = "1" ]; then
        # Generation happens after the mtime harvest; compile the new bytes
        # explicitly rather than consulting the stale source timestamp cache.
        _compile "$RUNNER_EMBED_SRC" "$RUNNER_EMBED_OBJ"
        REBUILT=1
    else
        _build_objects "$RUNNER_EMBED_SRC"
    fi
}

function _build_exe()
{
	echo ":: Building '$BINARY_NAME' ..."
	if [ ! -f "$SRC_FILE" ]; then echo -e "error no source file. add a file with $0 add src/file.c" && exit; fi
	if [ ! -d "$BUILD_DIR" ]; then mkdir "$BUILD_DIR" && echo ":: created build dir"; fi
	_build_embed
	_harvest_mtimes
	local -a srcs=()
	local -a objs=()
	local src
	while IFS= read -r src; do
		if [ -n "$src" ]; then srcs+=("$src"); fi
	done < "$SRC_FILE"
	REBUILT=0
	_build_objects "${srcs[@]}" "$EMBED_SRC"
	for src in "${srcs[@]}"; do
		objs+=("$(_obj_for "$src")")
	done
	objs+=("$EMBED_OBJ")
    # Shared runtime objects may have been rebuilt above. Refresh their times
    # before deciding whether the independently linked runner needs updating.
    _harvest_mtimes
    _build_runner
    _build_runner_embed
    objs+=("$RUNNER_EMBED_OBJ")
	# Relink only when something was rebuilt or the binary is behind.
	if [ "$REBUILT" = "0" ] && [ -f "$BUILD_DIR/$BINARY_NAME" ] &&
		! _newer_than "$BUILD_DIR/$BINARY_NAME" "${objs[@]}"; then
		return 0
	fi
	gcc $CFLAGS "${objs[@]}" $LDFLAGS -o "$BUILD_DIR/$BINARY_NAME"
}

# Build the allocation probe: the runtime compiled with -DOBY_ALLOC_STATS (the
# counters live in the constructors) and linked with --wrap, so a script's
# allocation counts and the total malloc/free counts come out together. Not
# part of `test`; see tools/alloc_probe.c.
function _build_alloc_probe()
{
	if [ ! -d "$BUILD_DIR" ]; then mkdir "$BUILD_DIR"; fi
	_build_embed
	gcc $CFLAGS -DOBY_ALLOC_STATS tools/alloc_probe.c \
		$(grep -v '^src/main.c$' "$SRC_FILE") "$EMBED_SRC" \
		$LDFLAGS -o "$BUILD_DIR/alloc_probe" \
		-Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc -Wl,--wrap=free
	echo ":: built $BUILD_DIR/alloc_probe"
}

# The profile build: the same binary with the dispatch counters on. The
# histogram goes to stderr at exit, so it never mixes with a script's output.
function _build_stats()
{
	if [ ! -d "$BUILD_DIR" ]; then mkdir "$BUILD_DIR"; fi
    _build_exe
	gcc $CFLAGS -DVM_STATS \
		$(cat "$SRC_FILE") "$EMBED_SRC" "$RUNNER_EMBED_SRC" \
		$LDFLAGS -o "$BUILD_DIR/oby_stats"
	echo ":: built $BUILD_DIR/oby_stats"
}

# Run one .oby test and print its result lines. Called in a subshell by the
# pool, so the ok/FAIL lines are the result; the caller counts them.
function _run_one_oby()
{
	local t="$1"
	local update="$2"
	local out
	local ec
	local actual
	local actual_err
	local golden
	local err_golden
	local golden_lf
	local actual_lf
	local want_lf
	local got_lf
	local test_ok

	case "$t" in
	*_runtime_error.oby)
		# Runtime error test: must fail when run (a `vm error`, not a crash).
		out=$(timeout 5 "$BUILD_DIR/$BINARY_NAME" "$t" 2>&1) && ec=0 || ec=$?
		if [ "$ec" -ne 0 ] && printf '%s' "$out" | grep -q "vm error"; then
			echo "  ok  $t (runtime error)"
		else
			echo "  FAIL $t (expected a runtime error)"
			printf '%s\n' "$out" | sed 's/^/        /'
		fi
		;;
	*_error.oby)
		# Diagnostics test: must report errors.
		out=$(timeout 5 "$BUILD_DIR/$BINARY_NAME" -check "$t" 2>&1) && ec=0 || ec=$?
		if [ "$ec" -ne 0 ]; then
			echo "  ok  $t (reports errors)"
		else
			echo "  FAIL $t (expected errors, none reported)"
		fi
		;;
	*_warning.oby)
		# Warning test: must compile cleanly, and report a warning.
		out=$(timeout 5 "$BUILD_DIR/$BINARY_NAME" -check "$t" 2>&1) && ec=0 || ec=$?
		if [ "$ec" -eq 0 ] && printf '%s' "$out" | grep -q "warning:"; then
			echo "  ok  $t (reports a warning)"
		else
			echo "  FAIL $t (expected a warning)"
			printf '%s\n' "$out" | sed 's/^/        /'
		fi
		;;
	*)
		# A passing test: exit 0; stdout must match `tests/<name>.out`, and
		# stderr must be empty — or match `tests/<name>.err`, for a test that
		# makes a warning on purpose.
		actual="$(mktemp)"
		actual_err="$(mktemp)"
		timeout 5 "$BUILD_DIR/$BINARY_NAME" "$t" >"$actual" 2>"$actual_err" && ec=0 || ec=$?
		golden="${t%.oby}.out"
		err_golden="${t%.oby}.err"
		if [ "$update" = "1" ] && [ "$ec" -eq 0 ]; then
			cp "$actual" "$golden"
			if [ -s "$actual_err" ]; then
				cp "$actual_err" "$err_golden"
			else
				rm -f "$err_golden"
			fi
		fi
		if [ "$ec" -ne 0 ]; then
			echo "  FAIL $t"
			sed 's/^/        /' "$actual"
			sed 's/^/        (stderr) /' "$actual_err"
		elif [ ! -f "$golden" ]; then
			echo "  FAIL $t (no golden file; run '$0 test-update' to create it)"
		else
			# Fold CRLF into LF on both sides before comparing.
			test_ok=1
			golden_lf="$(mktemp)"
			actual_lf="$(mktemp)"
			sed $'s/\r$//' "$golden" >"$golden_lf"
			sed $'s/\r$//' "$actual" >"$actual_lf"
			if ! cmp -s "$golden_lf" "$actual_lf"; then
				echo "  FAIL $t (output differs from $golden)"
				diff -u "$golden_lf" "$actual_lf" | sed 's/^/        /'
				test_ok=0
			fi
			rm -f "$golden_lf" "$actual_lf"
			if [ -f "$err_golden" ]; then
				want_lf="$(mktemp)"
				got_lf="$(mktemp)"
				sed $'s/\r$//' "$err_golden" >"$want_lf"
				sed $'s/\r$//' "$actual_err" >"$got_lf"
				if ! cmp -s "$want_lf" "$got_lf"; then
					echo "  FAIL $t (stderr differs from $err_golden)"
					diff -u "$want_lf" "$got_lf" | sed 's/^/        /'
					test_ok=0
				fi
				rm -f "$want_lf" "$got_lf"
			elif [ -s "$actual_err" ]; then
				echo "  FAIL $t (wrote to stderr)"
				sed 's/^/        /' "$actual_err"
				test_ok=0
			fi
			if [ "$test_ok" = "1" ]; then
				echo "  ok  $t"
			fi
		fi
		rm -f "$actual" "$actual_err"
		;;
	esac
	return 0
}

# Count result files: a file with an `ok` line is a pass, anything else a fail.
function _count_results()
{
	local -a files=("$@")
	local n=${#files[@]}
	local ok

	if [ "$n" -eq 0 ]; then return 0; fi
	ok=$(grep -l '^  ok ' "${files[@]}" 2>/dev/null | wc -l)
	PASS=$((PASS + ok))
	FAIL=$((FAIL + n - ok))
}

# Run every tests/*.oby in parallel. Each result is buffered to its own file
# and printed in test order, so the report reads the same as a serial run.
function _run_oby_tests()
{
	local update="$1"
	local -a jobs=()
	local -a results=()
	local i=0
	local t

	rm -rf "$RESULT_DIR"
	mkdir -p "$RESULT_DIR"
	for t in tests/*.oby; do
		i=$((i + 1))
		jobs+=("_run_one_oby '$t' '$update' > '$RESULT_DIR/oby-$(printf '%03d' "$i").txt' 2>&1")
	done
	if [ "${#jobs[@]}" -gt 0 ]; then
		_pool "${jobs[@]}"
	fi
	results=("$RESULT_DIR"/oby-*.txt)
	if [ "${#results[@]}" -gt 0 ]; then
		cat "${results[@]}"
	fi
	_count_results "${results[@]}"
}

# A C test binary is stale when it is missing, or older than its source, its
# own object, or any shared object it links.
function _c_test_stale()
{
	local c="$1"
	local name="$2"
	local obj="$OBJ_DIR/tests/$name.o"
	local dep="${obj%.o}.d"
	local bin="$BUILD_DIR/$name"
	local bin_t
	local o

	bin_t="${MTIME[$bin]:-}"
	if [ -z "$bin_t" ]; then return 0; fi
	if _stale "$c" "$obj" "$dep"; then return 0; fi
    if [ "$name" = "native_package_test" ] || [ "$name" = "native_package_allocation_failure_test" ] || [ "$name" = "native_foreign_test" ]; then
        local fixture
        for fixture in tests/fixtures/native_sdk/* tests/fixtures/native_ffi/*; do
            if [ "$fixture" -nt "$bin" ]; then return 0; fi
        done
    fi
	if [ "${MTIME[$obj]:-0}" -gt "$bin_t" ]; then return 0; fi
	for o in "${LIB_OBJS[@]}"; do
		if [ "${MTIME[$o]:-0}" -gt "$bin_t" ]; then return 0; fi
	done
	return 1
}

# Build one C test: its own object plus the shared objects. A failure leaves
# its log in $RESULT_DIR, which the run phase reports in order.
function _build_c_test()
{
	local c="$1"
	local name="$2"
	local obj="$OBJ_DIR/tests/$name.o"
	local log="$RESULT_DIR/$name.build.log"

	mkdir -p "$OBJ_DIR/tests"
	rm -f "$log"
	if ! gcc $CFLAGS -MMD -MP -c "$c" -o "$obj" >"$log" 2>&1; then
		rm -f "$obj"
		return 1
	fi
	local -a link_flags=()
    if [ "$name" = "native_foreign_test" ]; then
        mkdir -p "$BUILD_DIR/native-ffi-test"
        gcc $CFLAGS -fPIC -shared tests/fixtures/native_sdk/fixture.c tests/fixtures/native_ffi/large_scratch.c -o "$BUILD_DIR/native-ffi-test/libfixture.so" >>"$log" 2>&1 || return 1
        link_flags+=("-Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc")
    fi
    if [ "$name" = "native_package_allocation_failure_test" ] || [ "$name" = "io_input_allocation_failure_test" ]; then
        link_flags+=("-Wl,--wrap=calloc")
    fi
    if [ "$name" = "native_package_test" ] || [ "$name" = "native_package_allocation_failure_test" ] || [ "$name" = "native_foreign_test" ]; then
        local fixture_dir="$BUILD_DIR/native-sdk-fixture-$name"
        mkdir -p "$fixture_dir"
        if ! gcc $CFLAGS -c tests/fixtures/native_sdk/fixture.c -o "$fixture_dir/library.o" >>"$log" 2>&1 ||
           ! ar rcs "$fixture_dir/libfixture.a" "$fixture_dir/library.o" >>"$log" 2>&1 ||
           ! gcc $CFLAGS -DOBY_NATIVE_STATIC -c tests/fixtures/native_sdk/adapter.c -o "$fixture_dir/adapter.o" >>"$log" 2>&1; then
            return 1
        fi
        link_flags+=("$fixture_dir/adapter.o" "$fixture_dir/libfixture.a")
    fi
	if [ "$name" = "static_allocation_failure_test" ] || [ "$name" = "image_allocation_failure_test" ] || [ "$name" = "concurrency_handoff_allocation_failure_test" ] || [ "$name" = "worker_allocation_failure_test" ]; then
		link_flags+=("-Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc")
	fi
    if [ "$name" = "c_va_list_runtime_test" ]; then link_flags+=("-Wl,--wrap=malloc"); fi
    if [ "$name" = "c_callback_allocation_failure_test" ]; then link_flags+=("-Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=ffi_closure_alloc"); fi
    if [ "$name" = "thread_language_test" ]; then link_flags+=("-Wl,--wrap=pthread_create,--wrap=calloc"); fi
    if [ "$name" = "thread_outcome_test" ]; then link_flags+=("-Wl,--wrap=malloc,--wrap=calloc,--wrap=pthread_mutex_init,--wrap=pthread_join"); fi
    local -a test_objects=("${LIB_OBJS[@]}")
    if [ "$name" = "frontend_independence_test" ] || [ "$name" = "vm_independence_test" ] || [ "$name" = "image_allocation_failure_test" ] || [ "$name" = "worker_allocation_failure_test" ]; then
        local manifest=.frontend-sources
        if [ "$name" != "frontend_independence_test" ]; then manifest=.vm-sources; fi
        test_objects=()
        local source
        while IFS= read -r source; do
            if [ -n "$source" ]; then test_objects+=("$(_obj_for "$source")"); fi
        done < "$manifest"
        if [ "$name" = "frontend_independence_test" ]; then test_objects+=("$EMBED_OBJ"); fi
    fi
	if ! gcc $CFLAGS "$obj" "${test_objects[@]}" "${link_flags[@]}" $LDFLAGS -o "$BUILD_DIR/$name" >>"$log" 2>&1; then
		return 1
	fi
	rm -f "$log"
	return 0
}

# Run one C test binary and print its result lines.
function _run_one_c_test()
{
	local c="$1"
	local name="$2"
	local out
	local ec

	# mallinfo2 counts freed chunks held in glibc's thread cache as in use.
	# Disable that cache for the heap-growth measurement only.
	if [ "$name" = "vm_memory_test" ]; then
		local -x GLIBC_TUNABLES="${GLIBC_TUNABLES:+$GLIBC_TUNABLES:}glibc.malloc.tcache_count=0"
	fi
	out=$(timeout 5 "$BUILD_DIR/$name" 2>&1) && ec=0 || ec=$?
	if [ "$ec" -eq 0 ]; then
		echo "  ok  $c"
	else
		echo "  FAIL $c"
		printf '%s\n' "$out" | sed 's/^/        /'
	fi
	return 0
}

# Build the stale C tests in parallel, then run them all in parallel. Each
# tests/*.c is a standalone test of a C primitive and must exit 0. A build
# failure is reported in test order from its log; the tests use distinct
# scratch directories, so running them together is safe.
function _run_c_tests()
{
	local -a jobs=()
	local -a runs=()
	local -a results=()
	local c
	local name
	local log
	local res
	local i=0

	mkdir -p "$RESULT_DIR"
	for c in tests/*.c; do
		name="$(basename "$c" .c)"
		if _c_test_stale "$c" "$name"; then
			jobs+=("_build_c_test '$c' '$name'")
		fi
	done
	if [ "${#jobs[@]}" -gt 0 ]; then
		_pool "${jobs[@]}"
	fi
	for c in tests/*.c; do
		name="$(basename "$c" .c)"
		i=$((i + 1))
		res="$RESULT_DIR/c-$(printf '%03d' "$i").txt"
		log="$RESULT_DIR/$name.build.log"
		if [ -f "$log" ]; then
			{
				echo "  FAIL $c (build)"
				sed 's/^/        /' "$log"
			} > "$res"
			continue
		fi
		runs+=("_run_one_c_test '$c' '$name' > '$res' 2>&1")
	done
	if [ "${#runs[@]}" -gt 0 ]; then
		_pool "${runs[@]}"
	fi
	results=("$RESULT_DIR"/c-*.txt)
	if [ "${#results[@]}" -gt 0 ]; then
		cat "${results[@]}"
	fi
	_count_results "${results[@]}"
}

# Run the .oby and C tests. A passing .oby test must exit 0, its stdout must
# match its `tests/<name>.out` golden file, and it must write nothing to stderr;
# CRLF and LF compare equal, because the repository lives on Windows and either
# side can be rewritten by an editor. Behaviour that depends on carriage returns
# is checked inside the test, not by the golden. `*_error.oby` must fail with
# diagnostics, `*_runtime_error.oby` must fail at runtime, and `*_warning.oby`
# must compile cleanly while reporting a warning. With `update` = 1 a passing
# test rewrites its golden instead of being compared to it.
function _run_tests()
{
	local update="$1"
	local src

	PASS=0
	FAIL=0

	_build_exe
	_harvest_mtimes

	# The shared objects every C test links: the whole compiler without main.c.
	LIB_OBJS=()
	while IFS= read -r src; do
		if [ -n "$src" ] && [ "$src" != "src/main.c" ]; then
			LIB_OBJS+=("$(_obj_for "$src")")
		fi
	done < "$SRC_FILE"
	LIB_OBJS+=("$EMBED_OBJ" "$RUNNER_EMBED_OBJ")

	set +e
	_run_oby_tests "$update"
	_run_c_tests
    if python3 tests/native_project_test.py; then PASS=$((PASS + 1)); else FAIL=$((FAIL + 1)); fi
    if python3 tests/native_ffi_test.py; then PASS=$((PASS + 1)); else FAIL=$((FAIL + 1)); fi
    if python3 tests/native_source_test.py; then PASS=$((PASS + 1)); else FAIL=$((FAIL + 1)); fi
    if python3 tests/c_pointer_array_enum_ffi_test.py; then PASS=$((PASS + 1)); else FAIL=$((FAIL + 1)); fi
    if python3 tests/incomplete_type_ffi_test.py; then PASS=$((PASS + 1)); else FAIL=$((FAIL + 1)); fi
    if python3 tests/c_varargs_ffi_test.py; then PASS=$((PASS + 1)); else FAIL=$((FAIL + 1)); fi
    if python3 tests/c_va_list_ffi_test.py; then PASS=$((PASS + 1)); else FAIL=$((FAIL + 1)); fi
    if python3 tests/c_callback_ffi_test.py; then PASS=$((PASS + 1)); else FAIL=$((FAIL + 1)); fi
    if python3 tests/bool_ffi_test.py; then PASS=$((PASS + 1)); else FAIL=$((FAIL + 1)); fi
    if python3 tests/int8_ffi_test.py; then PASS=$((PASS + 1)); else FAIL=$((FAIL + 1)); fi
    if python3 tests/uint16_ffi_test.py; then PASS=$((PASS + 1)); else FAIL=$((FAIL + 1)); fi
    if python3 tests/inline_array_ffi_test.py; then PASS=$((PASS + 1)); else FAIL=$((FAIL + 1)); fi
    if python3 tests/raylib_inventory_test.py; then PASS=$((PASS + 1)); else FAIL=$((FAIL + 1)); fi
    if python3 tests/parameter_pack_artifact_test.py; then PASS=$((PASS + 1)); else FAIL=$((FAIL + 1)); fi
    if python3 tests/large_struct_package_test.py; then PASS=$((PASS + 1)); else FAIL=$((FAIL + 1)); fi
	set -e
	echo ":: $PASS passed, $FAIL failed"
	if [ "$FAIL" -ne 0 ]; then return 1; fi
	return 0
}


if [ $# -eq 0 ]; then
	_build_exe
else
	case "$1" in
        "native-sdk-fixture")
            python3 tools/build_native_fixture.py
            ;;
        "bindgen")
            shift
            python3 tools/bindgen.py "$@"
            ;;
        "native-fixture")
            python3 tools/build_ffi_fixture.py
            ;;
    "scaf"|"scaffold")
            if [ -e "$SRC_FILE" ] || [ -e "src" ] || [ -e "main.c" ]; then
                    echo "error: project already appears to be initialized"
                    exit 1
            fi
            mkdir -p src
            mkdir -p include

            cat > src/main.c <<EOF
#include <stdio.h>

int main(void)
{
printf("Hello, $BINARY_NAME!\\n");
return 0;
}

EOF
            printf '%s' "src/main.c\n" > "$SRC_FILE"
            echo ":: project scaffold build"
            echo ":: Run '$0 run' to build and execute"
            ;;
	"run")
		_build_exe
		echo ":: running $BINARY_NAME"
		shift
		BINARY_ARGS=$@
		set +e
		./$BUILD_DIR/$BINARY_NAME $@
		__exit_code=$?
		set -e
		echo ":: exit($__exit_code): $BINARY_NAME $BINARY_ARGS"
		exit $__exit_code
		;;
	"clean")
		if [ -d "build" ]; then
			rm -rf "./build"
			echo ":: Cleaned build directory ..."
		fi
		;;
	"add")
		touch "$SRC_FILE"

		shift

		if [ $# -eq 0 ]; then
			echo "usage: $0 add <files/globs>"
			exit 1
		fi
		for file in "$@"; do
			if [ -d "$file" ]; then
				echo "ignoring $file/"
				continue
			fi

			if [ ! -f "$file" ]; then
				echo "$file doesnt exist"
				continue
			fi

			if grep -Fxq "$file" "$SRC_FILE"; then
				echo "$file already present"
				continue
			fi

			printf '%s\n' "$file" >> "$SRC_FILE"
			echo "added $file"
		done

		;;
	"remove")
		if [ ! -f "$SRC_FILE" ]; then
			echo "no source file list"
			exit 1
		fi

		shift

		if [ $# -eq 0 ]; then
			echo "usage: $0 remove <files/globs>"
			exit 1
		fi

		for file in "$@"; do
			if [ -d "$file" ]; then
				echo "ignoring $file/"
				continue
			fi

			if ! grep -Fxq "$file" "$SRC_FILE"; then
				echo "$file not present"
				continue
			fi

			echo "removing $file"

			tmp_file="$(mktemp)"

			grep -Fxv "$file" "$SRC_FILE" > "$tmp_file"

			mv "$tmp_file" "$SRC_FILE"
		done
		;;
	"sources")
		if [ -f "$SRC_FILE" ]; then
			cat "$SRC_FILE"
		fi
		;;
    "runtime")
        mkdir -p "$BUILD_DIR"
        _harvest_mtimes
        REBUILT=0
        _build_runner
        ;;
    "vm")
        mkdir -p "$BUILD_DIR"
        _harvest_mtimes
        mapfile -t vm_sources < .vm-sources
        REBUILT=0
        _build_objects "${vm_sources[@]}"
        vm_objects=()
        for source in "${vm_sources[@]}"; do vm_objects+=("$(_obj_for "$source")"); done
        rm -f "$BUILD_DIR/liboby-vm.a"
        ar rcs "$BUILD_DIR/liboby-vm.a" "${vm_objects[@]}"
        ;;
    "frontend")
        mkdir -p "$BUILD_DIR"
        _build_embed
        _harvest_mtimes
        mapfile -t frontend_sources < .frontend-sources
        REBUILT=0
        _build_objects "${frontend_sources[@]}" "$EMBED_SRC"
        frontend_objects=()
        for source in "${frontend_sources[@]}" "$EMBED_SRC"; do frontend_objects+=("$(_obj_for "$source")"); done
        rm -f "$BUILD_DIR/liboby-frontend.a"
        ar rcs "$BUILD_DIR/liboby-frontend.a" "${frontend_objects[@]}"
        ;;
	"test")
		_run_tests 0
		;;
	"alloc-probe")
		_build_alloc_probe
		;;
	"stats")
		_build_stats
		;;
	"bench")
		_build_exe
		shift
		bash benchmarks/run.sh "$@"
		;;
	"test-update")
		_run_tests 1
		;;
	"config")
		if [ -f "$SRC_FILE" ]; then
			echo ":: source files"
			cat "$SRC_FILE"
			echo ":: prelude"
			echo "$PRELUDE_DIR -> $EMBED_SRC"
			echo ":: objects"
			echo "$OBJ_DIR"
			echo ":: jobs"
			echo "$JOBS"
			echo ":: gcc flags"
			echo "$CFLAGS"
		fi
		;;
	"help"|"-help"|"h"|"-h")
		echo ":: available commands"
		echo " scaf	- creates basic project scaffold"
		echo " run	- builds and runs the project and passes args"
		echo " bindgen  - generate Oby/libffi metadata from a C header (author tool)"
		echo " native-sdk-fixture - build the optional SDK adapter example"
		echo " native-fixture - build the adapter-free libffi fixture package"
		echo " runtime  - build the compiler-free oby-run executable"
		echo " frontend - build liboby-frontend.a without the VM or native implementations"
		echo " vm       - build liboby-vm.a without the compiler or standard native host"
		echo " test	- runs tests/*.oby (*_error.oby must report errors, *_runtime_error.oby must fail at runtime, *_warning.oby must report a warning, other .oby must match tests/*.out) and tests/*.c"
		echo " test-update	- rewrite tests/*.out golden files from current output"
		echo " alloc-probe	- builds build/alloc_probe, the allocation counter probe"
		echo " stats	- builds build/oby_stats, the -DVM_STATS profile build"
		echo " bench	- times benchmarks/*.oby (median of N runs; --bundle adds the startup run)"
		echo " add	- adds a source file to the build config"
		echo " remove	- removes a source file from the build config"
		echo " sources  - displays source file inputs"
		echo " config   - displays cflags and source file inputs"
		echo ":: environment"
		echo " JOBS	- parallel compile/test jobs (default: nproc)"
		;;
	*)
		echo ":: Unknown option '$1'"
		exit 1
		;;
	esac
fi
