cmake_minimum_required(VERSION 3.18)

project(
  bubblewrap
  VERSION 0.8.1
  LANGUAGES C
)

include(GNUInstallDirs)
include(CheckCCompilerFlag)

set(BWRAP_SELINUX AUTO CACHE STRING "Enable optional SELinux support (AUTO, ON or OFF)")
set_property(CACHE BWRAP_SELINUX PROPERTY STRINGS AUTO ON OFF)
set(BWRAP_MAN AUTO CACHE STRING "Generate the man page (AUTO, ON or OFF)")
set_property(CACHE BWRAP_MAN PROPERTY STRINGS AUTO ON OFF)
option(BWRAP_REQUIRE_USERNS "Require user namespaces by default when installed setuid" OFF)
option(BWRAP_TESTS "Build tests" ON)
option(BWRAP_BASH_COMPLETION "Install bash completion script" ON)
option(BWRAP_ZSH_COMPLETION "Install zsh completion script" ON)
set(BWRAP_BASH_COMPLETION_DIR "" CACHE PATH "Install bash completion script in this directory")
set(BWRAP_ZSH_COMPLETION_DIR "" CACHE PATH "Install zsh completion script in this directory")
set(BWRAP_PYTHON "" CACHE FILEPATH "Path to Python 3, or empty to use python3")

# Keep this in sync with ostree, except remove -Werror=declaration-after-statement
set(BWRAP_WARNING_CANDIDATES
  -Werror=shadow
  -Werror=empty-body
  -Werror=strict-prototypes
  -Werror=missing-prototypes
  -Werror=implicit-function-declaration
  -Werror=pointer-arith
  -Werror=init-self
  -Werror=missing-declarations
  -Werror=return-type
  -Werror=overflow
  -Werror=int-conversion
  -Werror=parenthesis
  -Werror=incompatible-pointer-types
  -Werror=misleading-indentation
  -Werror=missing-include-dirs
  -Werror=aggregate-return
  # Extra warnings specific to bubblewrap
  -Werror=switch-default
  -Wswitch-enum
  # Deliberately not warning about these, ability to zero-initialize
  # a struct is a feature
  -Wno-missing-field-initializers
  -Wno-error=missing-field-initializers
)
set(BWRAP_FORMAT_WARNING_CANDIDATES
  -Werror=format=2
  -Werror=format-security
  -Werror=format-nonliteral
)

set(BWRAP_WARNINGS -Wall -Wextra)
# The -Wformat-* warnings are only accepted when -Wformat is in effect,
# which -Wall provides for the real compilation.
set(CMAKE_REQUIRED_FLAGS -Wformat)
foreach(flag IN LISTS BWRAP_WARNING_CANDIDATES BWRAP_FORMAT_WARNING_CANDIDATES)
  string(MAKE_C_IDENTIFIER "BWRAP_HAS${flag}" flag_var)
  check_c_compiler_flag(${flag} ${flag_var})
  if(${flag_var})
    list(APPEND BWRAP_WARNINGS ${flag})
  endif()
endforeach()
unset(CMAKE_REQUIRED_FLAGS)

find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBCAP REQUIRED IMPORTED_TARGET libcap)
# The configuration document reader (src/bwrap-config-document.c) is part of
# libbwrap, so that a launcher parses a document with the reader bwrap uses.
pkg_check_modules(LIBYAML REQUIRED IMPORTED_TARGET yaml-0.1)

set(HAVE_SELINUX OFF)
set(HAVE_SELINUX_2_3 OFF)
if(NOT BWRAP_SELINUX STREQUAL "OFF")
  pkg_check_modules(SELINUX IMPORTED_TARGET libselinux>=2.1.9)
  if(SELINUX_FOUND)
    set(HAVE_SELINUX ON)
    pkg_check_modules(SELINUX_2_3 libselinux>=2.3)
    if(SELINUX_2_3_FOUND)
      set(HAVE_SELINUX_2_3 ON)
    endif()
  elseif(BWRAP_SELINUX STREQUAL "ON")
    message(FATAL_ERROR "*** SELinux support requested but libselinux >= 2.1.9 not found")
  endif()
endif()

if(BWRAP_REQUIRE_USERNS)
  set(ENABLE_REQUIRE_USERNS ON)
endif()

configure_file(config.h.in config.h @ONLY)

# Everything except the command line front end lives in libbwrap, so that
# embedders (and the tests) can link it without the CLI. The sources are
# compiled once into an object library and packaged both as a static library
# (for the self-contained command line tool) and as a shared one (for
# embedders such as the Python module).
add_library(bwrap_objects OBJECT
  src/bwrap-config-document.c
  src/bwrap-engine.c
  src/bwrap-options.c
  src/bwrap-spawn.c
  src/bind-mount.c
  src/network.c
  src/utils.c
)
set_target_properties(bwrap_objects PROPERTIES
  POSITION_INDEPENDENT_CODE ON
  # Only what include/bwrap.h marks as BWRAP_API leaves the shared library.
  C_VISIBILITY_PRESET hidden
)
target_include_directories(bwrap_objects PUBLIC
  ${CMAKE_CURRENT_BINARY_DIR}
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_compile_definitions(bwrap_objects PUBLIC _GNU_SOURCE)
target_compile_options(bwrap_objects PRIVATE ${BWRAP_WARNINGS})
target_link_libraries(bwrap_objects PRIVATE PkgConfig::LIBYAML)

add_library(bwrap_static STATIC $<TARGET_OBJECTS:bwrap_objects>)
add_library(bwrap_shared SHARED $<TARGET_OBJECTS:bwrap_objects>)
set_target_properties(bwrap_shared PROPERTIES
  VERSION ${PROJECT_VERSION}
  SOVERSION ${PROJECT_VERSION_MAJOR}
)
foreach(bwrap_library bwrap_static bwrap_shared)
  set_target_properties(${bwrap_library} PROPERTIES OUTPUT_NAME bwrap)
  target_include_directories(${bwrap_library} PUBLIC
    ${CMAKE_CURRENT_BINARY_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_compile_definitions(${bwrap_library} PUBLIC _GNU_SOURCE)
  target_link_libraries(${bwrap_library} PUBLIC PkgConfig::LIBCAP PkgConfig::LIBYAML)
  if(TARGET PkgConfig::SELINUX)
    target_link_libraries(${bwrap_library} PUBLIC PkgConfig::SELINUX)
  endif()
endforeach()

# The command line tool is a thin client over libbwrap, linked statically so
# that the installed binary stays self-contained (it may be installed setuid
# and re-executed through /proc/self/exe).
# Docker images: the broker runs inside a container of the Docker daemon and
# hands the layers over as detached mounts; the resolver drives it. Neither
# is part of libbwrap, which only knows about layers.
option(BWRAP_DOCKER "Build the Docker image layer support" ON)

# Where an installed bwrap finds its broker. A launcher that installs bwrap
# under its own name and directory (dario installs it as
# /usr/libexec/dario/dario-bwrap) points this at that directory.
set(BWRAP_DOCKER_BROKER_DIR "${CMAKE_INSTALL_FULL_LIBEXECDIR}/bwrap" CACHE PATH
  "Directory of the installed bwrap-docker-broker")

if(BWRAP_DOCKER)
  add_executable(bwrap_docker_broker src/bwrap-docker-broker.c)
  set_target_properties(bwrap_docker_broker PROPERTIES
    OUTPUT_NAME bwrap-docker-broker
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/libexec
  )
  target_compile_options(bwrap_docker_broker PRIVATE ${BWRAP_WARNINGS})
  # The broker runs inside the target image, which may have an older libc or
  # none at all; a static binary is the only thing that runs everywhere.
  target_link_options(bwrap_docker_broker PRIVATE -static)

  add_library(bwrap_docker STATIC src/bwrap-docker.c)
  set_target_properties(bwrap_docker PROPERTIES POSITION_INDEPENDENT_CODE ON)
  target_include_directories(bwrap_docker PUBLIC
    ${CMAKE_CURRENT_BINARY_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_compile_definitions(bwrap_docker PUBLIC _GNU_SOURCE)
  target_compile_definitions(bwrap_docker PRIVATE
    BWRAP_DOCKER_BROKER_BUILD_PATH="$<TARGET_FILE:bwrap_docker_broker>"
    BWRAP_DOCKER_BROKER_INSTALL_PATH="${BWRAP_DOCKER_BROKER_DIR}/bwrap-docker-broker"
  )
  target_compile_options(bwrap_docker PRIVATE ${BWRAP_WARNINGS})
  target_link_libraries(bwrap_docker PUBLIC bwrap_static)
endif()

add_executable(bwrap cli/main.c)
target_link_libraries(bwrap PRIVATE bwrap_static)
if(TARGET bwrap_docker)
  target_link_libraries(bwrap PRIVATE bwrap_docker)
  target_compile_definitions(bwrap PRIVATE BWRAP_DOCKER)
endif()
install(TARGETS bwrap RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
if(TARGET bwrap_docker_broker)
  install(TARGETS bwrap_docker_broker
    RUNTIME DESTINATION ${BWRAP_DOCKER_BROKER_DIR})
endif()

# The library and its public header, for embedders that link libbwrap
# themselves. The Python extension is not installed: it is built and used
# from the build tree.
install(TARGETS bwrap_static bwrap_shared
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
)
install(FILES include/bwrap.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

# The man page is built from DocBook XML, which needs the Docbook XSL
# stylesheets to be resolvable by xsltproc.
set(DOCBOOK_XSL
  http://docbook.sourceforge.net/release/xsl/current/manpages/docbook.xsl)
if(NOT BWRAP_MAN STREQUAL "OFF")
  find_program(XSLTPROC xsltproc)
  set(build_man_page OFF)
  if(XSLTPROC)
    execute_process(
      COMMAND ${XSLTPROC} --nonet ${DOCBOOK_XSL}
      RESULT_VARIABLE docbook_xsl_result
      OUTPUT_QUIET
      ERROR_QUIET
    )
    if(docbook_xsl_result EQUAL 0)
      message(STATUS "Docbook XSL found, man page enabled")
      set(build_man_page ON)
    endif()
  endif()
  if(NOT build_man_page)
    if(BWRAP_MAN STREQUAL "ON")
      message(FATAL_ERROR "Man page requested, but Docbook XSL stylesheets not found")
    endif()
    message(STATUS "Docbook XSL not found, man page disabled automatically")
  endif()
endif()

if(build_man_page)
  add_custom_command(
    OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/bwrap.1
    COMMAND
      ${XSLTPROC} --nonet
      --stringparam man.output.quietly 1
      --stringparam funcsynopsis.style ansi
      --stringparam man.th.extra1.suppress 1
      --stringparam man.authors.section.enabled 0
      --stringparam man.copyright.section.enabled 0
      -o ${CMAKE_CURRENT_BINARY_DIR}/bwrap.1
      ${DOCBOOK_XSL} ${CMAKE_CURRENT_SOURCE_DIR}/bwrap.xml
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/bwrap.xml
    COMMENT "Generating bwrap.1"
    VERBATIM
  )
  add_custom_target(man ALL DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/bwrap.1)
  install(FILES ${CMAKE_CURRENT_BINARY_DIR}/bwrap.1
    DESTINATION ${CMAKE_INSTALL_MANDIR}/man1)
endif()

# Turn an absolute directory located below the install prefix into a relative
# one, so that "cmake --install <dir> --prefix <other>" still honours the
# prefix given at install time.
function(bwrap_relative_install_dir dir out_var)
  set(prefix_slash "${CMAKE_INSTALL_PREFIX}/")
  string(LENGTH "${prefix_slash}" prefix_len)
  string(FIND "${dir}" "${prefix_slash}" prefix_pos)
  if(prefix_pos EQUAL 0)
    string(SUBSTRING "${dir}" ${prefix_len} -1 dir)
  endif()
  set(${out_var} "${dir}" PARENT_SCOPE)
endfunction()

if(BWRAP_BASH_COMPLETION)
  if(BWRAP_BASH_COMPLETION_DIR STREQUAL "")
    pkg_check_modules(BASH_COMPLETION bash-completion>=2.0)
    if(BASH_COMPLETION_FOUND)
      execute_process(
        COMMAND ${PKG_CONFIG_EXECUTABLE}
          --define-variable=prefix=${CMAKE_INSTALL_PREFIX}
          --define-variable=datadir=${CMAKE_INSTALL_FULL_DATADIR}
          --variable=completionsdir bash-completion
        OUTPUT_VARIABLE BWRAP_BASH_COMPLETION_DIR
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
      )
    endif()
  endif()
  if(BWRAP_BASH_COMPLETION_DIR STREQUAL "")
    set(BWRAP_BASH_COMPLETION_DIR
      ${CMAKE_INSTALL_FULL_DATADIR}/bash-completion/completions)
  endif()
  bwrap_relative_install_dir("${BWRAP_BASH_COMPLETION_DIR}" BWRAP_BASH_COMPLETION_DIR)
  install(FILES completions/bash/bwrap DESTINATION ${BWRAP_BASH_COMPLETION_DIR})
endif()

if(BWRAP_ZSH_COMPLETION)
  if(BWRAP_ZSH_COMPLETION_DIR STREQUAL "")
    set(BWRAP_ZSH_COMPLETION_DIR ${CMAKE_INSTALL_FULL_DATADIR}/zsh/site-functions)
  endif()
  bwrap_relative_install_dir("${BWRAP_ZSH_COMPLETION_DIR}" BWRAP_ZSH_COMPLETION_DIR)
  install(FILES completions/zsh/_bwrap DESTINATION ${BWRAP_ZSH_COMPLETION_DIR})
endif()

option(BWRAP_SSH
  "Build the interactive sandbox support: an init process with the vendored Dropbear SSH server linked in"
  ON)
if(BWRAP_SSH)
  # The vendored Dropbear defaults the build type for the whole project when
  # none is given; make that default ours explicitly instead of inheriting it
  # as a side effect of adding the subdirectory.
  if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
  endif()

  # The vendored Dropbear has its own install rules; EXCLUDE_FROM_ALL keeps
  # them out of our install, and we install only what an interactive sandbox
  # needs at runtime.
  add_subdirectory(third_party/dropbear EXCLUDE_FROM_ALL)

  # The init process of an interactive sandbox: pid 1 inside it, and the SSH
  # server is linked into it rather than started as a daemon next to it.
  add_executable(bwrap_ssh_init src/ssh-init.c)
  set_target_properties(bwrap_ssh_init PROPERTIES OUTPUT_NAME bwrap-ssh-init)
  target_link_libraries(bwrap_ssh_init PRIVATE dropbear_server)
  # dropbearkey generates the host key of every sandbox at runtime.
  add_dependencies(bwrap_ssh_init dropbearkey)

  install(TARGETS bwrap_ssh_init dropbearkey
    RUNTIME DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/bwrap)
endif()

option(BWRAP_PYTHON_MODULE "Build the Python extension module" ON)
find_package(Python3 COMPONENTS Interpreter Development.Module)
if(BWRAP_PYTHON_MODULE AND Python3_Interpreter_FOUND AND Python3_Development.Module_FOUND)
  # The package is bwrap/_bwrap.so plus bwrap/__init__.py; the programs it
  # needs at run time are shipped next to it, so that a wheel is
  # self-contained. A system install puts the package where Python looks
  # for it and the programs into libexec.
  add_library(bwrap_python MODULE python/bwrapmodule.c)
  set_target_properties(bwrap_python PROPERTIES
    PREFIX ""
    SUFFIX ".so"
    OUTPUT_NAME _bwrap
    LIBRARY_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/python/bwrap
    # Only PyInit__bwrap leaves the module; the helpers compiled into it
    # must not take over names such as die or warn in the interpreter.
    C_VISIBILITY_PRESET hidden
  )
  if(SKBUILD)
    # A wheel carries no libbwrap.so: the extension is linked statically, so
    # that it has nothing to find at run time.
    target_link_libraries(bwrap_python PRIVATE bwrap_static Python3::Module)
  else()
    target_link_libraries(bwrap_python PRIVATE bwrap_shared Python3::Module)
    # The installed module finds the installed library next to it.
    set_target_properties(bwrap_python PROPERTIES
      INSTALL_RPATH "$ORIGIN/../.."
    )
  endif()

  # The build tree is importable as well: the package directory is
  # ${CMAKE_CURRENT_BINARY_DIR}/python.
  add_custom_command(TARGET bwrap_python POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      ${CMAKE_CURRENT_SOURCE_DIR}/python/bwrap/__init__.py
      ${CMAKE_CURRENT_BINARY_DIR}/python/bwrap/__init__.py
    VERBATIM
  )

  if(SKBUILD)
    # A wheel: everything under bwrap/, so that the package finds its
    # programs in its own directory.
    install(TARGETS bwrap_python LIBRARY DESTINATION bwrap COMPONENT python)
    install(FILES python/bwrap/__init__.py DESTINATION bwrap COMPONENT python)
    set(bwrap_helper_destination bwrap/libexec)
  else()
    install(TARGETS bwrap_python
      LIBRARY DESTINATION ${Python3_SITEARCH}/bwrap)
    install(FILES python/bwrap/__init__.py
      DESTINATION ${Python3_SITEARCH}/bwrap)
    set(bwrap_helper_destination ${CMAKE_INSTALL_LIBEXECDIR}/bwrap)
  endif()
  if(TARGET bwrap_docker)
    install(TARGETS bwrap_docker_broker
      RUNTIME DESTINATION ${bwrap_helper_destination} COMPONENT python)
    # The resolver is not part of libbwrap and uses the internal helpers of
    # utils.c, which the shared library does not export; compile both into
    # the module.
    target_sources(bwrap_python PRIVATE src/bwrap-docker.c src/utils.c)
    target_compile_definitions(bwrap_python PRIVATE
      BWRAP_HAVE_DOCKER
      BWRAP_DOCKER_BROKER_BUILD_PATH="$<TARGET_FILE:bwrap_docker_broker>"
      BWRAP_DOCKER_BROKER_INSTALL_PATH="${BWRAP_DOCKER_BROKER_DIR}/bwrap-docker-broker"
    )
  endif()
  if(TARGET bwrap_ssh_init)
    # interactive() disappears from the module when the SSH support is off.
    install(TARGETS bwrap_ssh_init dropbearkey
      RUNTIME DESTINATION ${bwrap_helper_destination} COMPONENT python)
    target_compile_definitions(bwrap_python PRIVATE
      BWRAP_HAVE_SSH=1
      BWRAP_SSH_INIT_BUILD_PATH="$<TARGET_FILE:bwrap_ssh_init>"
      BWRAP_DROPBEARKEY_BUILD_PATH="$<TARGET_FILE:dropbearkey>"
      BWRAP_SSH_INIT_INSTALL_PATH="${CMAKE_INSTALL_FULL_LIBEXECDIR}/bwrap/bwrap-ssh-init"
      BWRAP_DROPBEARKEY_INSTALL_PATH="${CMAKE_INSTALL_FULL_LIBEXECDIR}/bwrap/dropbearkey"
    )
  endif()
elseif(BWRAP_PYTHON_MODULE)
  message(STATUS "Python development files not found, the Python module is disabled")
endif()

if(BWRAP_TESTS)
  enable_testing()

  add_executable(test-utils tests/test-utils.c)
  add_executable(try-syscall tests/try-syscall.c)
  add_executable(test-libbwrap tests/test-libbwrap.c)
  foreach(test_target test-utils try-syscall test-libbwrap)
    target_include_directories(${test_target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_options(${test_target} PRIVATE ${BWRAP_WARNINGS})
    set_target_properties(${test_target} PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/tests)
  endforeach()
  target_link_libraries(test-utils PRIVATE bwrap_static)
  target_link_libraries(test-libbwrap PRIVATE bwrap_static)
  target_compile_definitions(test-libbwrap PRIVATE
    BWRAP_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")

  find_program(BASH_PROGRAM bash REQUIRED)
  if(BWRAP_PYTHON STREQUAL "")
    find_program(PYTHON_PROGRAM python3 REQUIRED)
  else()
    find_program(PYTHON_PROGRAM ${BWRAP_PYTHON} REQUIRED)
  endif()

  add_test(NAME configuration-reference
    COMMAND ${PYTHON_PROGRAM} ${CMAKE_CURRENT_SOURCE_DIR}/ci/render-config-reference.py --check)

  # The tests look for try-syscall in $G_TEST_BUILDDIR/tests and for the
  # helper scripts in $G_TEST_SRCDIR/tests.
  set(test_environment
    "BWRAP=$<TARGET_FILE:bwrap>"
    "G_TEST_BUILDDIR=${CMAKE_CURRENT_BINARY_DIR}"
    "G_TEST_SRCDIR=${CMAKE_CURRENT_SOURCE_DIR}"
  )

  add_test(NAME test-utils COMMAND test-utils)
  add_test(NAME test-libbwrap COMMAND test-libbwrap)

  # A root file system built from layers, with two directories standing in
  # for the layers of an image. Turning a directory into a detached mount
  # needs CAP_SYS_ADMIN, so the test runs in its own user namespace.
  find_program(UNSHARE_PROGRAM unshare)
  if(UNSHARE_PROGRAM)
    add_executable(test-rootfs-layers tests/test-rootfs-layers.c)
    target_link_libraries(test-rootfs-layers PRIVATE bwrap_static)
    target_compile_options(test-rootfs-layers PRIVATE ${BWRAP_WARNINGS})

    # The program the layer-only sandbox runs. It has to be static: the
    # sandbox has nothing of the host in it.
    add_executable(layer-probe tests/layer-probe.c)
    target_link_options(layer-probe PRIVATE -static)

    set_target_properties(test-rootfs-layers PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/tests)
    add_test(NAME test-rootfs-layers
      COMMAND ${UNSHARE_PROGRAM} -rm $<TARGET_FILE:test-rootfs-layers>
              $<TARGET_FILE:layer-probe>)
  endif()

  if(TARGET bwrap_docker)
    # Preloaded into bwrap to make its side of the broker conversation fail.
    add_library(test-docker-shim MODULE tests/docker-shim.c)
    target_link_libraries(test-docker-shim PRIVATE ${CMAKE_DL_LIBS})
    add_test(NAME test-docker-image
      COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/test-docker-image.sh
              $<TARGET_FILE:bwrap>)
    set_tests_properties(test-docker-image PROPERTIES SKIP_RETURN_CODE 77
      ENVIRONMENT "BWRAP_TEST_SHIM_LIBRARY=$<TARGET_FILE:test-docker-shim>")

    # The layer mounts the broker hands out must stay read-only for whoever
    # holds them: they are the host's containerd snapshot store.
    add_executable(test-docker-layer-lock tests/test-docker-layer-lock.c)
    target_link_libraries(test-docker-layer-lock PRIVATE bwrap_docker)
    target_include_directories(test-docker-layer-lock PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_options(test-docker-layer-lock PRIVATE ${BWRAP_WARNINGS})
    set_target_properties(test-docker-layer-lock PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/tests)
    add_test(NAME test-docker-layer-lock
      COMMAND sh -c "exec \"$1\" \"\${BWRAP_TEST_IMAGE:-ubuntu:24.04}\""
              test-docker-layer-lock $<TARGET_FILE:test-docker-layer-lock>)
    set_tests_properties(test-docker-layer-lock PROPERTIES SKIP_RETURN_CODE 77)
  endif()
  set(script_tests
    test-config-check.sh
    test-run.sh
    test-seccomp.py
    test-specifying-pidns.sh
    test-specifying-userns.sh
  )
  foreach(script IN LISTS script_tests)
    if(script MATCHES "\\.py$")
      set(interpreter ${PYTHON_PROGRAM})
    else()
      set(interpreter ${BASH_PROGRAM})
    endif()
    add_test(NAME ${script}
      COMMAND ${interpreter} ${CMAKE_CURRENT_SOURCE_DIR}/tests/${script})
  endforeach()
  set_tests_properties(test-utils ${script_tests} PROPERTIES
    ENVIRONMENT "${test_environment}")

  add_test(NAME example/config.yml
    COMMAND $<TARGET_FILE:bwrap> ${CMAKE_CURRENT_SOURCE_DIR}/examples/config.yml)

  # The Python extension is optional: without Python development files the
  # module and its test are simply not built.
  if(TARGET bwrap_python)
    add_test(NAME test_libbwrap.py
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_libbwrap.py)
    set_tests_properties(test_libbwrap.py PROPERTIES
      ENVIRONMENT "PYTHONPATH=${CMAKE_CURRENT_BINARY_DIR}/python;BWRAP=$<TARGET_FILE:bwrap>")

    # The examples are run against the module that was just built, so they
    # cannot rot.
    set(example_scripts
      01_background_command.py
      02_script_in_workspace.py
      03_offline_build.py
      04_interactive_ssh.py
      05_command_line_options.py
      06_docker_image.py
    )
    foreach(example IN LISTS example_scripts)
      add_test(NAME example/${example}
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/examples/${example})
      set_tests_properties(example/${example} PROPERTIES
        ENVIRONMENT "PYTHONPATH=${CMAKE_CURRENT_BINARY_DIR}/python"
        SKIP_RETURN_CODE 77)
    endforeach()

    if(TARGET bwrap_ssh_init)
      add_test(NAME test_libbwrap_interactive.py
        COMMAND ${Python3_EXECUTABLE}
          ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_libbwrap_interactive.py)
      set_tests_properties(test_libbwrap_interactive.py PROPERTIES
        ENVIRONMENT "PYTHONPATH=${CMAKE_CURRENT_BINARY_DIR}/python")
    endif()
  endif()
endif()

