project('microlua', 'c',
    version: '1.0.0',
    default_options: ['c_std=c99', 'warning_level=3']
)

cc = meson.get_compiler('c')

# Hosted binaries (the REPL and the C test executables) must resolve the libm
# calls that the freestanding core emits when its Math* macros lower through
# __builtin_* (sin/cos/pow/...). The static core itself stays libc/libm-free
# (enforced by the guard suite); only the final host binaries link -lm. This is
# a no-op on platforms whose libm lives in the base C library (e.g. macOS
# libSystem), so it is required: false.
m_dep = cc.find_library('m', required: false)

# Debug mode option - enables libc and debug output
debug_mode = get_option('buildtype') == 'debug'
compiler_enabled = get_option('compiler')
memory_diagnostics = get_option('memory_diagnostics')

shared_c_args = [
    compiler_enabled ? '-DMLUA_ENABLE_COMPILER=1' : '-DMLUA_ENABLE_COMPILER=0',
]
if memory_diagnostics
    shared_c_args += ['-DMLUA_MEMORY_DIAGNOSTICS=1']
endif

port_header = get_option('port_header')
port = get_option('port')
if port_header != ''
    shared_c_args += ['-DMLUA_PORT_HEADER="' + port_header + '"']
elif port == 'generic64'
    shared_c_args += ['-DMLUA_PORT_HEADER="ports/generic64.h"']
elif port == 'generic32'
    shared_c_args += ['-DMLUA_PORT_HEADER="ports/generic32.h"']
elif port == 'cortex-m'
    shared_c_args += ['-DMLUA_PORT_HEADER="ports/cortex_m.h"']
elif port == 'riscv32'
    shared_c_args += ['-DMLUA_PORT_HEADER="ports/riscv32.h"']
elif port == 'ti84ce'
    shared_c_args += ['-DMLUA_PORT_HEADER="ports/ti84ce.h"']
elif port == 'irix-mips'
    shared_c_args += ['-DMLUA_PORT_HEADER="ports/irix_mips.h"']
endif

size_c_args = []
size_link_args = []
if not debug_mode
    if cc.has_argument('-Oz')
        size_c_args += ['-Oz']
    elif cc.has_argument('-Os')
        size_c_args += ['-Os']
    endif

    # Keep release executables small. On Darwin, -x removes local symbols from
    # the linked Mach-O and -dead_strip drops unused sections/symbols.
    if cc.has_link_argument('-Wl,-x')
        size_link_args += ['-Wl,-x']
    endif
    if cc.has_link_argument('-Wl,-dead_strip')
        size_link_args += ['-Wl,-dead_strip']
    endif
endif

microlua_sources = [
    'src/MLuaCore.c',
    'src/MLuaValue.c',
    'src/MLuaAlloc.c',
    'src/MLuaGC.c',
    'src/MLuaString.c',
    'src/MLuaTable.c',
    'src/MLuaUTF8.c',
    'src/MLuaCode.c',
    'src/MLuaVerify.c',
    'src/MLuaDump.c',
    'src/MLuaUndump.c',
    'src/MLuaFunc.c',
    'src/MLuaThread.c',
    'src/MLuaConvert.c',
    'src/library/MLuaMathLib.c',
    'src/library/MLuaCoroLib.c',
    'src/library/MLuaStringLib.c',
    'src/library/MLuaTableLib.c',
    'src/library/MLuaBaseLib.c',
]

if compiler_enabled
    microlua_sources += [
        'src/MLuaLex.c',
        'src/MLuaParse.c',
    ]
endif

microlua_inc = include_directories('src', 'src/library')

# Library c_args: freestanding in release, libc+debug in debug.
if debug_mode
    lib_c_args = shared_c_args
else
    lib_c_args = ['-ffreestanding', '-fno-builtin', '-fno-stack-protector',
                  ] + shared_c_args + size_c_args
endif

# The VM's dispatch loop is built without the machine outliner (-Oz enables
# it on Apple clang/LLVM): it moves repeated instruction runs out of hot
# handlers into shared OUTLINED_FUNCTIONs, so any edit anywhere in RunVM
# reshuffled which handlers paid a call -- +-5-10% swings on unrelated
# workloads. Without it the VM object is ~1.1 KB larger (arm64) and the
# table-heavy workloads 10-19% faster. Only this file: elsewhere the
# outliner is a plain size win.
vm_c_args = lib_c_args
if not debug_mode and cc.has_argument('-mno-outline')
    vm_c_args += ['-mno-outline']
endif
microlua_vm = static_library('microlua_vm', 'src/MLuaVM.c',
    include_directories: microlua_inc,
    c_args: vm_c_args,
)

microlua_lib = static_library('microlua', microlua_sources,
    include_directories: microlua_inc,
    c_args: lib_c_args,
    objects: microlua_vm.extract_all_objects(recursive: false),
    install: true
)

# REPL binary - always uses libc for I/O. It also links the OPTIONAL io/os
# extension (libc-dependent, deliberately NOT part of the freestanding core).
repl_c_args = shared_c_args + (debug_mode ? [] : size_c_args)
mlua_exe = executable('mlua', ['src/MLuaRepl.c', 'src/extensions/MLuaStdLib.c'],
    include_directories: microlua_inc,
    link_with: microlua_lib,
    dependencies: m_dep,
    c_args: repl_c_args,
    link_args: size_link_args,
    install: true
)

# Keep the native-memory profiler compiling as its diagnostic schema evolves.
# It is a hosted utility (libc I/O), not part of the freestanding library.
if compiler_enabled
    executable('mlua_memory_runner_smoke', 'bench/memory/mlua_memory_runner.c',
        include_directories: microlua_inc,
        link_with: microlua_lib,
        dependencies: m_dep,
        c_args: repl_c_args,
        build_by_default: true
    )
endif

# Tests
subdir('tests')
