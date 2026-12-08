cmake_minimum_required(VERSION 3.16)

project(
  bubblewrap
  VERSION 0.8.0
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

add_executable(
  bwrap
  cli/main.c
  src/bwrap-engine.c
  src/bwrap-options.c
  bind-mount.c
  network.c
  utils.c
)
target_include_directories(bwrap PRIVATE
  ${CMAKE_CURRENT_BINARY_DIR}
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_compile_definitions(bwrap PRIVATE _GNU_SOURCE)
target_compile_options(bwrap PRIVATE ${BWRAP_WARNINGS})
target_link_libraries(bwrap PRIVATE PkgConfig::LIBCAP)
if(TARGET PkgConfig::SELINUX)
  target_link_libraries(bwrap PRIVATE PkgConfig::SELINUX)
endif()
install(TARGETS bwrap RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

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

if(BWRAP_TESTS)
  enable_testing()

  add_executable(test-utils tests/test-utils.c utils.c)
  add_executable(try-syscall tests/try-syscall.c)
  foreach(test_target test-utils try-syscall)
    target_include_directories(${test_target} PRIVATE
      ${CMAKE_CURRENT_BINARY_DIR} ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_definitions(${test_target} PRIVATE _GNU_SOURCE)
    target_compile_options(${test_target} PRIVATE ${BWRAP_WARNINGS})
    set_target_properties(${test_target} PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/tests)
  endforeach()
  if(TARGET PkgConfig::SELINUX)
    target_link_libraries(test-utils PRIVATE PkgConfig::SELINUX)
  endif()

  find_program(BASH_PROGRAM bash REQUIRED)
  if(BWRAP_PYTHON STREQUAL "")
    find_program(PYTHON_PROGRAM python3 REQUIRED)
  else()
    find_program(PYTHON_PROGRAM ${BWRAP_PYTHON} REQUIRED)
  endif()

  # The tests look for try-syscall in $G_TEST_BUILDDIR/tests and for the
  # helper scripts in $G_TEST_SRCDIR/tests.
  set(test_environment
    "BWRAP=$<TARGET_FILE:bwrap>"
    "G_TEST_BUILDDIR=${CMAKE_CURRENT_BINARY_DIR}"
    "G_TEST_SRCDIR=${CMAKE_CURRENT_SOURCE_DIR}"
  )

  add_test(NAME test-utils COMMAND test-utils)
  set(script_tests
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
endif()
