cmake_minimum_required(VERSION 3.16)

project(dropbear VERSION 2026.94 LANGUAGES C)

# CMake build for Dropbear, replacing the autotools build (configure.ac,
# configure and Makefile.in are gone). The feature set is selected with the
# DROPBEAR_* options below and in src/default_options.h, as before.

include(GNUInstallDirs)
include(CheckCCompilerFlag)
include(CheckCSourceCompiles)
include(CheckFunctionExists)
include(CheckIncludeFile)
include(CheckStructHasMember)
include(CheckSymbolExists)
include(CheckTypeSize)

option(DROPBEAR_STATIC "Link the binaries statically" OFF)
option(DROPBEAR_HARDEN "Set hardened build flags" ON)
option(DROPBEAR_WERROR "Build with -Werror" OFF)
option(DROPBEAR_ZLIB "Include zlib compression support" ON)
option(DROPBEAR_PAM "Include PAM support" OFF)
option(DROPBEAR_SYSLOG "Include syslog support" ON)
option(DROPBEAR_SHADOW "Use shadow passwords if available" ON)
option(DROPBEAR_OPENPTY "Use openpty() if available" ON)
option(DROPBEAR_LASTLOG "Use lastlog even if detected" ON)
option(DROPBEAR_UTMP "Use utmp even if detected" ON)
option(DROPBEAR_UTMPX "Use utmpx even if detected" ON)
option(DROPBEAR_WTMP "Use wtmp even if detected" ON)
option(DROPBEAR_WTMPX "Use wtmpx even if detected" ON)
option(DROPBEAR_LOGINFUNC "Use login() and friends" ON)
option(DROPBEAR_PUTUTLINE "Use pututline() and friends" ON)
option(DROPBEAR_PUTUTXLINE "Use pututxline() and friends" ON)
option(DROPBEAR_PLUGIN "External public key authentication plugin (deprecated)" OFF)
set(DROPBEAR_LASTLOG_FILE "" CACHE FILEPATH "Specify lastlog location")

# ---------------------------------------------------------------- compiler ---

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "" FORCE)
endif()

set(DROPBEAR_C_FLAGS "")
foreach(flag -Wno-pointer-sign -fno-strict-overflow -Wundef)
  string(MAKE_C_IDENTIFIER "DROPBEAR_HAS${flag}" flag_var)
  check_c_compiler_flag(${flag} ${flag_var})
  if(${flag_var})
    list(APPEND DROPBEAR_C_FLAGS ${flag})
  endif()
endforeach()

if(DROPBEAR_HARDEN)
  if(NOT DROPBEAR_STATIC)
    check_c_compiler_flag(-fPIE HAVE_FPIE)
    if(HAVE_FPIE)
      list(APPEND DROPBEAR_C_FLAGS -fPIE)
      list(APPEND DROPBEAR_LINK_FLAGS -pie)
    endif()
    list(APPEND DROPBEAR_LINK_FLAGS -Wl,-z,now -Wl,-z,relro)
  endif()
  check_c_compiler_flag(-fstack-protector-strong HAVE_STACK_PROTECTOR_STRONG)
  if(HAVE_STACK_PROTECTOR_STRONG)
    list(APPEND DROPBEAR_C_FLAGS -fstack-protector-strong)
  else()
    check_c_compiler_flag(-fstack-protector HAVE_STACK_PROTECTOR)
    if(HAVE_STACK_PROTECTOR)
      list(APPEND DROPBEAR_C_FLAGS -fstack-protector --param=ssp-buffer-size=4)
    endif()
  endif()
  list(APPEND DROPBEAR_C_FLAGS -D_FORTIFY_SOURCE=2)
  foreach(flag -mfunction-return=thunk -mindirect-branch=thunk)
    string(MAKE_C_IDENTIFIER "DROPBEAR_HAS${flag}" flag_var)
    check_c_compiler_flag(${flag} ${flag_var})
    if(${flag_var})
      list(APPEND DROPBEAR_C_FLAGS ${flag})
    endif()
  endforeach()
endif()

if(DROPBEAR_WERROR)
  list(APPEND DROPBEAR_C_FLAGS -Werror)
endif()

# Large file support, as AC_SYS_LARGEFILE provided.
add_compile_definitions(_FILE_OFFSET_BITS=64)

# --------------------------------------------------------------- libraries ---

if(DROPBEAR_ZLIB)
  find_package(ZLIB REQUIRED)
  set(DROPBEAR_ZLIB_TARGET ZLIB::ZLIB)
else()
  set(DROPBEAR_C_FLAGS ${DROPBEAR_C_FLAGS} -DDISABLE_ZLIB)
  set(DROPBEAR_ZLIB_TARGET "")
endif()

if(DROPBEAR_PAM)
  find_library(PAM_LIBRARY pam REQUIRED)
  find_path(PAM_INCLUDE_DIR security/pam_appl.h REQUIRED)
  set(DROPBEAR_PAM_TARGET ${PAM_LIBRARY})
else()
  set(DROPBEAR_C_FLAGS ${DROPBEAR_C_FLAGS} -DDISABLE_PAM)
  set(DROPBEAR_PAM_TARGET "")
endif()

# crypt() lives in libcrypt on Linux; only the server needs it.
check_function_exists(crypt HAVE_CRYPT_IN_LIBC)
find_library(CRYPT_LIBRARY crypt)
if(CRYPT_LIBRARY)
  set(HAVE_CRYPT ON)
  set(DROPBEAR_CRYPT_TARGET ${CRYPT_LIBRARY})
elseif(HAVE_CRYPT_IN_LIBC)
  set(HAVE_CRYPT ON)
  set(DROPBEAR_CRYPT_TARGET "")
else()
  set(HAVE_CRYPT OFF)
  set(DROPBEAR_CRYPT_TARGET "")
endif()

set(DROPBEAR_UTIL_TARGET "")
if(DROPBEAR_OPENPTY)
  find_library(UTIL_LIBRARY util)
  if(UTIL_LIBRARY)
    check_function_exists(openpty HAVE_OPENPTY_IN_LIBC)
    # openpty() and login() are in libutil on glibc systems.
    set(CMAKE_REQUIRED_LIBRARIES ${UTIL_LIBRARY})
    check_function_exists(openpty HAVE_OPENPTY)
    check_function_exists(login HAVE_LOGIN)
    unset(CMAKE_REQUIRED_LIBRARIES)
    if(HAVE_OPENPTY)
      set(DROPBEAR_UTIL_TARGET ${UTIL_LIBRARY})
    endif()
  else()
    check_function_exists(openpty HAVE_OPENPTY)
    check_function_exists(login HAVE_LOGIN)
  endif()
endif()
if(DROPBEAR_LOGINFUNC)
  if(NOT HAVE_LOGIN AND DROPBEAR_UTIL_TARGET)
    set(CMAKE_REQUIRED_LIBRARIES ${DROPBEAR_UTIL_TARGET})
    check_function_exists(login HAVE_LOGIN)
    unset(CMAKE_REQUIRED_LIBRARIES)
  endif()
endif()
if(DROPBEAR_PAM)
  check_function_exists(pam_fail_delay HAVE_PAM_FAIL_DELAY)
endif()

# ----------------------------------------------------------------- checks ---

check_include_file(stdio.h HAVE_STDIO_H)
check_include_file(stdlib.h HAVE_STDLIB_H)
check_include_file(string.h HAVE_STRING_H)
check_include_file(strings.h HAVE_STRINGS_H)
check_include_file(inttypes.h HAVE_INTTYPES_H)
check_include_file(stdint.h HAVE_STDINT_H)
check_include_file(unistd.h HAVE_UNISTD_H)
check_include_file(sys/types.h HAVE_SYS_TYPES_H)
check_include_file(sys/stat.h HAVE_SYS_STAT_H)
check_include_file(sys/select.h HAVE_SYS_SELECT_H)
check_include_file(sys/socket.h HAVE_SYS_SOCKET_H)
check_include_file(sys/wait.h HAVE_SYS_WAIT_H)
check_include_file(netinet/in.h HAVE_NETINET_IN_H)
check_include_file(netinet/tcp.h HAVE_NETINET_TCP_H)
check_include_file(netinet/in_systm.h HAVE_NETINET_IN_SYSTM_H)
check_include_file(crypt.h HAVE_CRYPT_H)
check_include_file(pty.h HAVE_PTY_H)
check_include_file(libutil.h HAVE_LIBUTIL_H)
check_include_file(libgen.h HAVE_LIBGEN_H)
check_include_file(stropts.h HAVE_STROPTS_H)
check_include_file(utmp.h HAVE_UTMP_H)
check_include_file(utmpx.h HAVE_UTMPX_H)
check_include_file(lastlog.h HAVE_LASTLOG_H)
check_include_file(paths.h HAVE_PATHS_H)
check_include_file(util.h HAVE_UTIL_H)
check_include_file(netdb.h HAVE_NETDB_H)
check_include_file(security/pam_appl.h HAVE_SECURITY_PAM_APPL_H)
check_include_file(pam/pam_appl.h HAVE_PAM_PAM_APPL_H)
check_include_file(sys/uio.h HAVE_SYS_UIO_H)
check_include_file(linux/pkt_sched.h HAVE_LINUX_PKT_SCHED_H)
check_include_file(sys/random.h HAVE_SYS_RANDOM_H)
check_include_file(sys/prctl.h HAVE_SYS_PRCTL_H)
check_include_file(endian.h HAVE_ENDIAN_H)
check_include_file(sys/endian.h HAVE_SYS_ENDIAN_H)
check_include_file(mach/mach_time.h HAVE_MACH_MACH_TIME_H)
check_include_file(shadow.h HAVE_SHADOW_H)

check_function_exists(getpass HAVE_GETPASS)
check_function_exists(getspnam HAVE_GETSPNAM)
check_function_exists(getusershell HAVE_GETUSERSHELL)
check_function_exists(putenv HAVE_PUTENV)
check_function_exists(clearenv HAVE_CLEARENV)
check_function_exists(strlcpy HAVE_STRLCPY)
check_function_exists(strlcat HAVE_STRLCAT)
check_function_exists(daemon HAVE_DAEMON)
check_function_exists(basename HAVE_BASENAME)
check_function_exists(_getpty HAVE__GETPTY)
check_function_exists(getaddrinfo HAVE_GETADDRINFO)
check_function_exists(freeaddrinfo HAVE_FREEADDRINFO)
check_function_exists(getnameinfo HAVE_GETNAMEINFO)
check_function_exists(fork HAVE_FORK)
check_function_exists(writev HAVE_WRITEV)
check_function_exists(getgrouplist HAVE_GETGROUPLIST)
check_function_exists(fexecve HAVE_FEXECVE)
check_function_exists(gai_strerror HAVE_GAI_STRERROR)
check_function_exists(endutent HAVE_ENDUTENT)
check_function_exists(getutent HAVE_GETUTENT)
check_function_exists(getutid HAVE_GETUTID)
check_function_exists(getutline HAVE_GETUTLINE)
check_function_exists(pututline HAVE_PUTUTLINE)
check_function_exists(setutent HAVE_SETUTENT)
check_function_exists(utmpname HAVE_UTMPNAME)
check_function_exists(endutxent HAVE_ENDUTXENT)
check_function_exists(getutxent HAVE_GETUTXENT)
check_function_exists(getutxid HAVE_GETUTXID)
check_function_exists(getutxline HAVE_GETUTXLINE)
check_function_exists(pututxline HAVE_PUTUTXLINE)
check_function_exists(setutxent HAVE_SETUTXENT)
check_function_exists(utmpxname HAVE_UTMPXNAME)
check_function_exists(logout HAVE_LOGOUT)
check_function_exists(updwtmp HAVE_UPDWTMP)
check_function_exists(logwtmp HAVE_LOGWTMP)
check_function_exists(setresgid HAVE_SETRESGID)
check_function_exists(htole64 HAVE_HTOLE64)
check_function_exists(clock_gettime HAVE_CLOCK_GETTIME)
check_function_exists(mach_absolute_time HAVE_MACH_ABSOLUTE_TIME)
check_function_exists(explicit_bzero HAVE_EXPLICIT_BZERO)
check_function_exists(memset_s HAVE_MEMSET_S)
check_function_exists(getrandom HAVE_GETRANDOM)

set(CMAKE_EXTRA_INCLUDE_FILES stdint.h)
check_type_size(uint8_t HAVE_UINT8_T)
set(CMAKE_EXTRA_INCLUDE_FILES sys/types.h)
check_type_size(u_int8_t HAVE_U_INT8_T)
set(CMAKE_EXTRA_INCLUDE_FILES stdint.h)
check_type_size(uint16_t HAVE_UINT16_T)
set(CMAKE_EXTRA_INCLUDE_FILES sys/types.h)
check_type_size(u_int16_t HAVE_U_INT16_T)
set(CMAKE_EXTRA_INCLUDE_FILES stdint.h)
check_type_size(uint32_t HAVE_UINT32_T)
set(CMAKE_EXTRA_INCLUDE_FILES sys/types.h)
check_type_size(u_int32_t HAVE_U_INT32_T)
set(CMAKE_EXTRA_INCLUDE_FILES sys/types.h)
check_type_size(uid_t HAVE_UID_T)
set(CMAKE_EXTRA_INCLUDE_FILES sys/types.h)
check_type_size(gid_t HAVE_GID_T)
set(CMAKE_EXTRA_INCLUDE_FILES sys/types.h)
check_type_size(mode_t HAVE_MODE_T)
set(CMAKE_EXTRA_INCLUDE_FILES sys/types.h)
check_type_size(pid_t HAVE_PID_T)
set(CMAKE_EXTRA_INCLUDE_FILES stddef.h)
check_type_size(size_t HAVE_SIZE_T)
set(CMAKE_EXTRA_INCLUDE_FILES sys/socket.h)
check_type_size(socklen_t HAVE_SOCKLEN_T)
unset(CMAKE_EXTRA_INCLUDE_FILES)

check_c_source_compiles("
#include <sys/types.h>
#include <sys/socket.h>
int main(void) { return sizeof(struct sockaddr_storage) == 0; }
" HAVE_STRUCT_SOCKADDR_STORAGE)

check_c_source_compiles("
#include <sys/types.h>
#include <netinet/in.h>
int main(void) { return sizeof(struct sockaddr_in6) == 0; }
" HAVE_STRUCT_SOCKADDR_IN6)

check_c_source_compiles("
#include <sys/types.h>
#include <netinet/in.h>
int main(void) { return sizeof(struct in6_addr) == 0; }
" HAVE_STRUCT_IN6_ADDR)

check_c_source_compiles("
#include <sys/types.h>
#include <sys/socket.h>
#include <netdb.h>
int main(void) { return sizeof(struct addrinfo) == 0; }
" HAVE_STRUCT_ADDRINFO)

if(HAVE_GAI_STRERROR)
  check_c_source_compiles("
#include <sys/types.h>
#include <sys/socket.h>
#include <netdb.h>
const char *gai_strerror(int);
int main(void) { char *str = gai_strerror(0); return str == 0; }
" HAVE_CONST_GAI_STRERROR_PROTO)
endif()

check_c_source_compiles("
#include <assert.h>
int main(void) { static_assert(1 == 1, \"bad ram?\"); return 0; }
" HAVE_STATIC_ASSERT)

check_c_source_compiles("
#include <assert.h>
int main(void) { _Static_assert(1 == 1, \"cosmic rays?\"); return 0; }
" HAVE_UNDERSCORE_STATIC_ASSERT)

# select() argument types, as AC_FUNC_SELECT_ARGTYPES determined them.
check_c_source_compiles("
#include <sys/types.h>
#include <sys/select.h>
#include <sys/time.h>
int main(void) { select(0, 0, 0, 0, 0); return 0; }
" SELECT_TYPE_ARG1)
check_c_source_compiles("
#include <sys/types.h>
#include <sys/select.h>
#include <sys/time.h>
int main(void) { fd_set s; select(0, &s, &s, &s, 0); return 0; }
" SELECT_TYPE_ARG234)
check_c_source_compiles("
#include <sys/types.h>
#include <sys/select.h>
#include <sys/time.h>
int main(void) { struct timeval t; select(0, 0, 0, 0, &t); return 0; }
" SELECT_TYPE_ARG5)

# htole64() may be a macro rather than a function.
check_c_source_compiles("
#include <sys/types.h>
#include <endian.h>
int main(void) { return (int) htole64(1); }
" HAVE_DECL_HTOLE64)



if(HAVE_UTMP_H)
  check_struct_has_member("struct utmp" ut_host "sys/types.h;utmp.h" HAVE_STRUCT_UTMP_UT_HOST)
endif()
if(HAVE_UTMP_H)
  check_struct_has_member("struct utmp" ut_pid "sys/types.h;utmp.h" HAVE_STRUCT_UTMP_UT_PID)
endif()
if(HAVE_UTMP_H)
  check_struct_has_member("struct utmp" ut_type "sys/types.h;utmp.h" HAVE_STRUCT_UTMP_UT_TYPE)
endif()
if(HAVE_UTMP_H)
  check_struct_has_member("struct utmp" ut_tv "sys/types.h;utmp.h" HAVE_STRUCT_UTMP_UT_TV)
endif()
if(HAVE_UTMP_H)
  check_struct_has_member("struct utmp" ut_id "sys/types.h;utmp.h" HAVE_STRUCT_UTMP_UT_ID)
endif()
if(HAVE_UTMP_H)
  check_struct_has_member("struct utmp" ut_addr "sys/types.h;utmp.h" HAVE_STRUCT_UTMP_UT_ADDR)
endif()
if(HAVE_UTMP_H)
  check_struct_has_member("struct utmp" ut_addr_v6 "sys/types.h;utmp.h" HAVE_STRUCT_UTMP_UT_ADDR_V6)
endif()
if(HAVE_UTMP_H)
  check_struct_has_member("struct utmp" ut_exit "sys/types.h;utmp.h" HAVE_STRUCT_UTMP_UT_EXIT)
endif()
if(HAVE_UTMP_H)
  check_struct_has_member("struct utmp" ut_time "sys/types.h;utmp.h" HAVE_STRUCT_UTMP_UT_TIME)
endif()
if(HAVE_UTMPX_H)
  check_struct_has_member("struct utmpx" ut_host "sys/types.h;sys/socket.h;utmpx.h" HAVE_STRUCT_UTMPX_UT_HOST)
endif()
if(HAVE_UTMPX_H)
  check_struct_has_member("struct utmpx" ut_syslen "sys/types.h;sys/socket.h;utmpx.h" HAVE_STRUCT_UTMPX_UT_SYSLEN)
endif()
if(HAVE_UTMPX_H)
  check_struct_has_member("struct utmpx" ut_type "sys/types.h;sys/socket.h;utmpx.h" HAVE_STRUCT_UTMPX_UT_TYPE)
endif()
if(HAVE_UTMPX_H)
  check_struct_has_member("struct utmpx" ut_id "sys/types.h;sys/socket.h;utmpx.h" HAVE_STRUCT_UTMPX_UT_ID)
endif()
if(HAVE_UTMPX_H)
  check_struct_has_member("struct utmpx" ut_addr "sys/types.h;sys/socket.h;utmpx.h" HAVE_STRUCT_UTMPX_UT_ADDR)
endif()
if(HAVE_UTMPX_H)
  check_struct_has_member("struct utmpx" ut_addr_v6 "sys/types.h;sys/socket.h;utmpx.h" HAVE_STRUCT_UTMPX_UT_ADDR_V6)
endif()
if(HAVE_UTMPX_H)
  check_struct_has_member("struct utmpx" ut_time "sys/types.h;sys/socket.h;utmpx.h" HAVE_STRUCT_UTMPX_UT_TIME)
endif()
if(HAVE_UTMPX_H)
  check_struct_has_member("struct utmpx" ut_tv "sys/types.h;sys/socket.h;utmpx.h" HAVE_STRUCT_UTMPX_UT_TV)
endif()

check_struct_has_member("struct sockaddr_storage" ss_family
  "sys/types.h;sys/socket.h" HAVE_STRUCT_SOCKADDR_STORAGE_SS_FAMILY)

# ------------------------------------------------------ login record files ---

# lastlog, utmp, wtmp, utmpx and wtmpx locations, detected exactly as
# configure.ac did: a system macro first, then a search of common paths.

set(UTMP_INCLUDE "
#include <sys/types.h>
#include <utmp.h>
#ifdef HAVE_UTMP_H
#include <utmp.h>
#endif
#ifdef HAVE_UTMPX_H
#include <utmpx.h>
#endif
#ifdef HAVE_LASTLOG_H
#include <lastlog.h>
#endif
#ifdef HAVE_PATHS_H
#include <paths.h>
#endif
")

check_c_source_compiles("${UTMP_INCLUDE}
int main(void) { char *lastlog = LASTLOG_FILE; return lastlog == 0; }
" DB_SYSTEM_LASTLOG_FILE)
check_c_source_compiles("${UTMP_INCLUDE}
int main(void) { char *lastlog = _PATH_LASTLOG; return lastlog == 0; }
" DB_SYSTEM_PATH_LASTLOG)

if(DROPBEAR_LASTLOG_FILE)
  set(CONF_LASTLOG_FILE "${DROPBEAR_LASTLOG_FILE}")
elseif(DB_SYSTEM_LASTLOG_FILE OR DB_SYSTEM_PATH_LASTLOG)
  set(CONF_LASTLOG_FILE "")
else()
  set(CONF_LASTLOG_FILE "")
  foreach(candidate /var/log/lastlog /usr/adm/lastlog /var/adm/lastlog
      /etc/security/lastlog)
    if(EXISTS ${candidate})
      set(CONF_LASTLOG_FILE ${candidate})
    endif()
  endforeach()
endif()
if(NOT DROPBEAR_LASTLOG)
  set(DISABLE_LASTLOG ON)
endif()

check_c_source_compiles("${UTMP_INCLUDE}
int main(void) { char *utmp = UTMP_FILE; return utmp == 0; }
" DB_SYSTEM_UTMP_FILE)
if(DB_SYSTEM_UTMP_FILE)
  set(CONF_UTMP_FILE "")
else()
  set(CONF_UTMP_FILE "")
  foreach(candidate /etc/utmp /usr/adm/utmp /var/run/utmp)
    if(EXISTS ${candidate})
      set(CONF_UTMP_FILE ${candidate})
    endif()
  endforeach()
  if(NOT CONF_UTMP_FILE)
    set(DISABLE_UTMP ON)
  endif()
endif()
if(NOT DROPBEAR_UTMP)
  set(DISABLE_UTMP ON)
endif()

check_c_source_compiles("${UTMP_INCLUDE}
int main(void) { char *wtmp = WTMP_FILE; return wtmp == 0; }
" DB_SYSTEM_WTMP_FILE)
if(DB_SYSTEM_WTMP_FILE)
  set(CONF_WTMP_FILE "")
else()
  set(CONF_WTMP_FILE "")
  foreach(candidate /usr/adm/wtmp /var/log/wtmp)
    if(EXISTS ${candidate})
      set(CONF_WTMP_FILE ${candidate})
    endif()
  endforeach()
  if(NOT CONF_WTMP_FILE)
    set(DISABLE_WTMP ON)
  endif()
endif()
if(NOT DROPBEAR_WTMP)
  set(DISABLE_WTMP ON)
endif()

check_c_source_compiles("${UTMP_INCLUDE}
int main(void) { char *utmpx = UTMPX_FILE; return utmpx == 0; }
" DB_SYSTEM_UTMPX_FILE)
if(DB_SYSTEM_UTMPX_FILE)
  set(CONF_UTMPX_FILE "")
else()
  set(CONF_UTMPX_FILE "")
  set(DISABLE_UTMPX ON)
endif()
if(NOT DROPBEAR_UTMPX)
  set(DISABLE_UTMPX ON)
endif()

check_c_source_compiles("${UTMP_INCLUDE}
int main(void) { char *wtmpx = WTMPX_FILE; return wtmpx == 0; }
" DB_SYSTEM_WTMPX_FILE)
if(DB_SYSTEM_WTMPX_FILE)
  set(CONF_WTMPX_FILE "")
else()
  set(CONF_WTMPX_FILE "")
  set(DISABLE_WTMPX ON)
endif()
if(NOT DROPBEAR_WTMPX)
  set(DISABLE_WTMPX ON)
endif()

if(NOT DROPBEAR_SYSLOG)
  set(DISABLE_SYSLOG ON)
endif()
if(NOT DROPBEAR_PUTUTLINE)
  set(DISABLE_PUTUTLINE ON)
endif()
if(NOT DROPBEAR_PUTUTXLINE)
  set(DISABLE_PUTUTXLINE ON)
endif()
if(NOT DROPBEAR_SHADOW OR NOT HAVE_SHADOW_H)
  set(DISABLE_SHADOW ON)
endif()
if(DROPBEAR_PLUGIN)
  set(DROPBEAR_PLUGIN_VALUE 1)
else()
  set(DROPBEAR_PLUGIN_VALUE 0)
endif()

if(EXISTS ${CMAKE_CURRENT_BINARY_DIR}/localoptions.h)
  set(LOCALOPTIONS_H_EXISTS ON)
endif()
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/src/distrooptions.h)
  set(DISTROOPTIONS_H_EXISTS ON)
endif()
if(DROPBEAR_STATIC)
  set(DROPBEAR_LINK_FLAGS ${DROPBEAR_LINK_FLAGS} -static)
endif()

set(PACKAGE_NAME "dropbear")
set(PACKAGE_TARNAME "dropbear")
set(PACKAGE_VERSION "${PROJECT_VERSION}")
set(PACKAGE_STRING "dropbear ${PROJECT_VERSION}")
set(PACKAGE_BUGREPORT "")
set(PACKAGE_URL "")

configure_file(src/config.h.cmake.in ${CMAKE_CURRENT_BINARY_DIR}/config.h @ONLY)

# default_options.h is wrapped in #ifndef guards before it is included.
add_custom_command(
  OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/default_options_guard.h
  COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/src/ifndef_wrapper.sh
          < ${CMAKE_CURRENT_SOURCE_DIR}/src/default_options.h
          > ${CMAKE_CURRENT_BINARY_DIR}/default_options_guard.h
  DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/default_options.h
          ${CMAKE_CURRENT_SOURCE_DIR}/src/ifndef_wrapper.sh
  VERBATIM
)
add_custom_target(dropbear_options
  DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/default_options_guard.h)

set(DROPBEAR_INCLUDE_DIRS
  ${CMAKE_CURRENT_BINARY_DIR}
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_CURRENT_SOURCE_DIR}/libtomcrypt/src/headers
  ${CMAKE_CURRENT_SOURCE_DIR}/libtommath
)

set(DROPBEAR_DEFINITIONS _GNU_SOURCE BUNDLED_LIBTOM=1)
if(LOCALOPTIONS_H_EXISTS)
  list(APPEND DROPBEAR_DEFINITIONS LOCALOPTIONS_H_EXISTS)
endif()
if(DISTROOPTIONS_H_EXISTS)
  list(APPEND DROPBEAR_DEFINITIONS DISTROOPTIONS_H_EXISTS)
endif()

# ------------------------------------------------------- bundled libtom* ---

set(LIBTOMMATH_SOURCES
  libtommath/bn_cutoffs.c
  libtommath/bn_deprecated.c
  libtommath/bn_mp_2expt.c
  libtommath/bn_mp_abs.c
  libtommath/bn_mp_add.c
  libtommath/bn_mp_add_d.c
  libtommath/bn_mp_addmod.c
  libtommath/bn_mp_and.c
  libtommath/bn_mp_clamp.c
  libtommath/bn_mp_clear.c
  libtommath/bn_mp_clear_multi.c
  libtommath/bn_mp_cmp.c
  libtommath/bn_mp_cmp_d.c
  libtommath/bn_mp_cmp_mag.c
  libtommath/bn_mp_cnt_lsb.c
  libtommath/bn_mp_complement.c
  libtommath/bn_mp_copy.c
  libtommath/bn_mp_count_bits.c
  libtommath/bn_mp_decr.c
  libtommath/bn_mp_div.c
  libtommath/bn_mp_div_2.c
  libtommath/bn_mp_div_2d.c
  libtommath/bn_mp_div_3.c
  libtommath/bn_mp_div_d.c
  libtommath/bn_mp_dr_is_modulus.c
  libtommath/bn_mp_dr_reduce.c
  libtommath/bn_mp_dr_setup.c
  libtommath/bn_mp_error_to_string.c
  libtommath/bn_mp_exch.c
  libtommath/bn_mp_expt_u32.c
  libtommath/bn_mp_exptmod.c
  libtommath/bn_mp_exteuclid.c
  libtommath/bn_mp_fread.c
  libtommath/bn_mp_from_sbin.c
  libtommath/bn_mp_from_ubin.c
  libtommath/bn_mp_fwrite.c
  libtommath/bn_mp_gcd.c
  libtommath/bn_mp_get_i32.c
  libtommath/bn_mp_get_i64.c
  libtommath/bn_mp_get_l.c
  libtommath/bn_mp_get_ll.c
  libtommath/bn_mp_get_mag_u32.c
  libtommath/bn_mp_get_mag_u64.c
  libtommath/bn_mp_get_mag_ul.c
  libtommath/bn_mp_get_mag_ull.c
  libtommath/bn_mp_grow.c
  libtommath/bn_mp_incr.c
  libtommath/bn_mp_init.c
  libtommath/bn_mp_init_copy.c
  libtommath/bn_mp_init_i32.c
  libtommath/bn_mp_init_i64.c
  libtommath/bn_mp_init_l.c
  libtommath/bn_mp_init_ll.c
  libtommath/bn_mp_init_multi.c
  libtommath/bn_mp_init_set.c
  libtommath/bn_mp_init_size.c
  libtommath/bn_mp_init_u32.c
  libtommath/bn_mp_init_u64.c
  libtommath/bn_mp_init_ul.c
  libtommath/bn_mp_init_ull.c
  libtommath/bn_mp_invmod.c
  libtommath/bn_mp_is_square.c
  libtommath/bn_mp_iseven.c
  libtommath/bn_mp_isodd.c
  libtommath/bn_mp_kronecker.c
  libtommath/bn_mp_lcm.c
  libtommath/bn_mp_log_u32.c
  libtommath/bn_mp_lshd.c
  libtommath/bn_mp_mod.c
  libtommath/bn_mp_mod_2d.c
  libtommath/bn_mp_mod_d.c
  libtommath/bn_mp_montgomery_calc_normalization.c
  libtommath/bn_mp_montgomery_reduce.c
  libtommath/bn_mp_montgomery_setup.c
  libtommath/bn_mp_mul.c
  libtommath/bn_mp_mul_2.c
  libtommath/bn_mp_mul_2d.c
  libtommath/bn_mp_mul_d.c
  libtommath/bn_mp_mulmod.c
  libtommath/bn_mp_neg.c
  libtommath/bn_mp_or.c
  libtommath/bn_mp_pack.c
  libtommath/bn_mp_pack_count.c
  libtommath/bn_mp_prime_fermat.c
  libtommath/bn_mp_prime_frobenius_underwood.c
  libtommath/bn_mp_prime_is_prime.c
  libtommath/bn_mp_prime_miller_rabin.c
  libtommath/bn_mp_prime_next_prime.c
  libtommath/bn_mp_prime_rabin_miller_trials.c
  libtommath/bn_mp_prime_rand.c
  libtommath/bn_mp_prime_strong_lucas_selfridge.c
  libtommath/bn_mp_radix_size.c
  libtommath/bn_mp_radix_smap.c
  libtommath/bn_mp_rand.c
  libtommath/bn_mp_read_radix.c
  libtommath/bn_mp_reduce.c
  libtommath/bn_mp_reduce_2k.c
  libtommath/bn_mp_reduce_2k_l.c
  libtommath/bn_mp_reduce_2k_setup.c
  libtommath/bn_mp_reduce_2k_setup_l.c
  libtommath/bn_mp_reduce_is_2k.c
  libtommath/bn_mp_reduce_is_2k_l.c
  libtommath/bn_mp_reduce_setup.c
  libtommath/bn_mp_root_u32.c
  libtommath/bn_mp_rshd.c
  libtommath/bn_mp_sbin_size.c
  libtommath/bn_mp_set.c
  libtommath/bn_mp_set_i32.c
  libtommath/bn_mp_set_i64.c
  libtommath/bn_mp_set_l.c
  libtommath/bn_mp_set_ll.c
  libtommath/bn_mp_set_u32.c
  libtommath/bn_mp_set_u64.c
  libtommath/bn_mp_set_ul.c
  libtommath/bn_mp_set_ull.c
  libtommath/bn_mp_shrink.c
  libtommath/bn_mp_signed_rsh.c
  libtommath/bn_mp_sqr.c
  libtommath/bn_mp_sqrmod.c
  libtommath/bn_mp_sqrt.c
  libtommath/bn_mp_sqrtmod_prime.c
  libtommath/bn_mp_sub.c
  libtommath/bn_mp_sub_d.c
  libtommath/bn_mp_submod.c
  libtommath/bn_mp_to_radix.c
  libtommath/bn_mp_to_sbin.c
  libtommath/bn_mp_to_ubin.c
  libtommath/bn_mp_ubin_size.c
  libtommath/bn_mp_unpack.c
  libtommath/bn_mp_xor.c
  libtommath/bn_mp_zero.c
  libtommath/bn_prime_tab.c
  libtommath/bn_s_mp_add.c
  libtommath/bn_s_mp_balance_mul.c
  libtommath/bn_s_mp_exptmod.c
  libtommath/bn_s_mp_exptmod_fast.c
  libtommath/bn_s_mp_get_bit.c
  libtommath/bn_s_mp_invmod_fast.c
  libtommath/bn_s_mp_invmod_slow.c
  libtommath/bn_s_mp_karatsuba_mul.c
  libtommath/bn_s_mp_karatsuba_sqr.c
  libtommath/bn_s_mp_montgomery_reduce_fast.c
  libtommath/bn_s_mp_mul_digs.c
  libtommath/bn_s_mp_mul_digs_fast.c
  libtommath/bn_s_mp_mul_high_digs.c
  libtommath/bn_s_mp_mul_high_digs_fast.c
  libtommath/bn_s_mp_prime_is_divisible.c
  libtommath/bn_s_mp_rand_jenkins.c
  libtommath/bn_s_mp_rand_platform.c
  libtommath/bn_s_mp_reverse.c
  libtommath/bn_s_mp_sqr.c
  libtommath/bn_s_mp_sqr_fast.c
  libtommath/bn_s_mp_sub.c
  libtommath/bn_s_mp_toom_mul.c
  libtommath/bn_s_mp_toom_sqr.c
)

set(LIBTOMCRYPT_SOURCES
  libtomcrypt/src/ciphers/aes/aes.c
  libtomcrypt/src/ciphers/anubis.c
  libtomcrypt/src/ciphers/blowfish.c
  libtomcrypt/src/ciphers/camellia.c
  libtomcrypt/src/ciphers/cast5.c
  libtomcrypt/src/ciphers/des.c
  libtomcrypt/src/ciphers/kasumi.c
  libtomcrypt/src/ciphers/khazad.c
  libtomcrypt/src/ciphers/kseed.c
  libtomcrypt/src/ciphers/multi2.c
  libtomcrypt/src/ciphers/noekeon.c
  libtomcrypt/src/ciphers/rc2.c
  libtomcrypt/src/ciphers/rc5.c
  libtomcrypt/src/ciphers/rc6.c
  libtomcrypt/src/ciphers/safer/safer.c
  libtomcrypt/src/ciphers/safer/saferp.c
  libtomcrypt/src/ciphers/skipjack.c
  libtomcrypt/src/ciphers/twofish/twofish.c
  libtomcrypt/src/ciphers/xtea.c
  libtomcrypt/src/encauth/ccm/ccm_add_aad.c
  libtomcrypt/src/encauth/ccm/ccm_add_nonce.c
  libtomcrypt/src/encauth/ccm/ccm_done.c
  libtomcrypt/src/encauth/ccm/ccm_init.c
  libtomcrypt/src/encauth/ccm/ccm_memory.c
  libtomcrypt/src/encauth/ccm/ccm_process.c
  libtomcrypt/src/encauth/ccm/ccm_reset.c
  libtomcrypt/src/encauth/ccm/ccm_test.c
  libtomcrypt/src/encauth/chachapoly/chacha20poly1305_add_aad.c
  libtomcrypt/src/encauth/chachapoly/chacha20poly1305_decrypt.c
  libtomcrypt/src/encauth/chachapoly/chacha20poly1305_done.c
  libtomcrypt/src/encauth/chachapoly/chacha20poly1305_encrypt.c
  libtomcrypt/src/encauth/chachapoly/chacha20poly1305_init.c
  libtomcrypt/src/encauth/chachapoly/chacha20poly1305_memory.c
  libtomcrypt/src/encauth/chachapoly/chacha20poly1305_setiv.c
  libtomcrypt/src/encauth/chachapoly/chacha20poly1305_setiv_rfc7905.c
  libtomcrypt/src/encauth/chachapoly/chacha20poly1305_test.c
  libtomcrypt/src/encauth/eax/eax_addheader.c
  libtomcrypt/src/encauth/eax/eax_decrypt.c
  libtomcrypt/src/encauth/eax/eax_decrypt_verify_memory.c
  libtomcrypt/src/encauth/eax/eax_done.c
  libtomcrypt/src/encauth/eax/eax_encrypt.c
  libtomcrypt/src/encauth/eax/eax_encrypt_authenticate_memory.c
  libtomcrypt/src/encauth/eax/eax_init.c
  libtomcrypt/src/encauth/eax/eax_test.c
  libtomcrypt/src/encauth/gcm/gcm_add_aad.c
  libtomcrypt/src/encauth/gcm/gcm_add_iv.c
  libtomcrypt/src/encauth/gcm/gcm_done.c
  libtomcrypt/src/encauth/gcm/gcm_gf_mult.c
  libtomcrypt/src/encauth/gcm/gcm_init.c
  libtomcrypt/src/encauth/gcm/gcm_memory.c
  libtomcrypt/src/encauth/gcm/gcm_mult_h.c
  libtomcrypt/src/encauth/gcm/gcm_process.c
  libtomcrypt/src/encauth/gcm/gcm_reset.c
  libtomcrypt/src/encauth/gcm/gcm_test.c
  libtomcrypt/src/encauth/ocb/ocb_decrypt.c
  libtomcrypt/src/encauth/ocb/ocb_decrypt_verify_memory.c
  libtomcrypt/src/encauth/ocb/ocb_done_decrypt.c
  libtomcrypt/src/encauth/ocb/ocb_done_encrypt.c
  libtomcrypt/src/encauth/ocb/ocb_encrypt.c
  libtomcrypt/src/encauth/ocb/ocb_encrypt_authenticate_memory.c
  libtomcrypt/src/encauth/ocb/ocb_init.c
  libtomcrypt/src/encauth/ocb/ocb_ntz.c
  libtomcrypt/src/encauth/ocb/ocb_shift_xor.c
  libtomcrypt/src/encauth/ocb/ocb_test.c
  libtomcrypt/src/encauth/ocb/s_ocb_done.c
  libtomcrypt/src/encauth/ocb3/ocb3_add_aad.c
  libtomcrypt/src/encauth/ocb3/ocb3_decrypt.c
  libtomcrypt/src/encauth/ocb3/ocb3_decrypt_last.c
  libtomcrypt/src/encauth/ocb3/ocb3_decrypt_verify_memory.c
  libtomcrypt/src/encauth/ocb3/ocb3_done.c
  libtomcrypt/src/encauth/ocb3/ocb3_encrypt.c
  libtomcrypt/src/encauth/ocb3/ocb3_encrypt_authenticate_memory.c
  libtomcrypt/src/encauth/ocb3/ocb3_encrypt_last.c
  libtomcrypt/src/encauth/ocb3/ocb3_init.c
  libtomcrypt/src/encauth/ocb3/ocb3_int_ntz.c
  libtomcrypt/src/encauth/ocb3/ocb3_int_xor_blocks.c
  libtomcrypt/src/encauth/ocb3/ocb3_test.c
  libtomcrypt/src/hashes/blake2b.c
  libtomcrypt/src/hashes/blake2s.c
  libtomcrypt/src/hashes/chc/chc.c
  libtomcrypt/src/hashes/helper/hash_file.c
  libtomcrypt/src/hashes/helper/hash_filehandle.c
  libtomcrypt/src/hashes/helper/hash_memory.c
  libtomcrypt/src/hashes/helper/hash_memory_multi.c
  libtomcrypt/src/hashes/md2.c
  libtomcrypt/src/hashes/md4.c
  libtomcrypt/src/hashes/md5.c
  libtomcrypt/src/hashes/rmd128.c
  libtomcrypt/src/hashes/rmd160.c
  libtomcrypt/src/hashes/rmd256.c
  libtomcrypt/src/hashes/rmd320.c
  libtomcrypt/src/hashes/sha1.c
  libtomcrypt/src/hashes/sha2/sha224.c
  libtomcrypt/src/hashes/sha2/sha256.c
  libtomcrypt/src/hashes/sha2/sha384.c
  libtomcrypt/src/hashes/sha2/sha512.c
  libtomcrypt/src/hashes/sha2/sha512_224.c
  libtomcrypt/src/hashes/sha2/sha512_256.c
  libtomcrypt/src/hashes/sha3.c
  libtomcrypt/src/hashes/sha3_test.c
  libtomcrypt/src/hashes/tiger.c
  libtomcrypt/src/hashes/whirl/whirl.c
  libtomcrypt/src/mac/blake2/blake2bmac.c
  libtomcrypt/src/mac/blake2/blake2bmac_file.c
  libtomcrypt/src/mac/blake2/blake2bmac_memory.c
  libtomcrypt/src/mac/blake2/blake2bmac_memory_multi.c
  libtomcrypt/src/mac/blake2/blake2bmac_test.c
  libtomcrypt/src/mac/blake2/blake2smac.c
  libtomcrypt/src/mac/blake2/blake2smac_file.c
  libtomcrypt/src/mac/blake2/blake2smac_memory.c
  libtomcrypt/src/mac/blake2/blake2smac_memory_multi.c
  libtomcrypt/src/mac/blake2/blake2smac_test.c
  libtomcrypt/src/mac/f9/f9_done.c
  libtomcrypt/src/mac/f9/f9_file.c
  libtomcrypt/src/mac/f9/f9_init.c
  libtomcrypt/src/mac/f9/f9_memory.c
  libtomcrypt/src/mac/f9/f9_memory_multi.c
  libtomcrypt/src/mac/f9/f9_process.c
  libtomcrypt/src/mac/f9/f9_test.c
  libtomcrypt/src/mac/hmac/hmac_done.c
  libtomcrypt/src/mac/hmac/hmac_file.c
  libtomcrypt/src/mac/hmac/hmac_init.c
  libtomcrypt/src/mac/hmac/hmac_memory.c
  libtomcrypt/src/mac/hmac/hmac_memory_multi.c
  libtomcrypt/src/mac/hmac/hmac_process.c
  libtomcrypt/src/mac/hmac/hmac_test.c
  libtomcrypt/src/mac/omac/omac_done.c
  libtomcrypt/src/mac/omac/omac_file.c
  libtomcrypt/src/mac/omac/omac_init.c
  libtomcrypt/src/mac/omac/omac_memory.c
  libtomcrypt/src/mac/omac/omac_memory_multi.c
  libtomcrypt/src/mac/omac/omac_process.c
  libtomcrypt/src/mac/omac/omac_test.c
  libtomcrypt/src/mac/pelican/pelican.c
  libtomcrypt/src/mac/pelican/pelican_memory.c
  libtomcrypt/src/mac/pelican/pelican_test.c
  libtomcrypt/src/mac/pmac/pmac_done.c
  libtomcrypt/src/mac/pmac/pmac_file.c
  libtomcrypt/src/mac/pmac/pmac_init.c
  libtomcrypt/src/mac/pmac/pmac_memory.c
  libtomcrypt/src/mac/pmac/pmac_memory_multi.c
  libtomcrypt/src/mac/pmac/pmac_ntz.c
  libtomcrypt/src/mac/pmac/pmac_process.c
  libtomcrypt/src/mac/pmac/pmac_shift_xor.c
  libtomcrypt/src/mac/pmac/pmac_test.c
  libtomcrypt/src/mac/poly1305/poly1305.c
  libtomcrypt/src/mac/poly1305/poly1305_file.c
  libtomcrypt/src/mac/poly1305/poly1305_memory.c
  libtomcrypt/src/mac/poly1305/poly1305_memory_multi.c
  libtomcrypt/src/mac/poly1305/poly1305_test.c
  libtomcrypt/src/mac/xcbc/xcbc_done.c
  libtomcrypt/src/mac/xcbc/xcbc_file.c
  libtomcrypt/src/mac/xcbc/xcbc_init.c
  libtomcrypt/src/mac/xcbc/xcbc_memory.c
  libtomcrypt/src/mac/xcbc/xcbc_memory_multi.c
  libtomcrypt/src/mac/xcbc/xcbc_process.c
  libtomcrypt/src/mac/xcbc/xcbc_test.c
  libtomcrypt/src/math/fp/ltc_ecc_fp_mulmod.c
  libtomcrypt/src/math/gmp_desc.c
  libtomcrypt/src/math/ltm_desc.c
  libtomcrypt/src/math/multi.c
  libtomcrypt/src/math/radix_to_bin.c
  libtomcrypt/src/math/rand_bn.c
  libtomcrypt/src/math/rand_prime.c
  libtomcrypt/src/math/tfm_desc.c
  libtomcrypt/src/misc/adler32.c
  libtomcrypt/src/misc/base64/base64_decode.c
  libtomcrypt/src/misc/base64/base64_encode.c
  libtomcrypt/src/misc/burn_stack.c
  libtomcrypt/src/misc/compare_testvector.c
  libtomcrypt/src/misc/crc32.c
  libtomcrypt/src/misc/crypt/crypt.c
  libtomcrypt/src/misc/crypt/crypt_argchk.c
  libtomcrypt/src/misc/crypt/crypt_cipher_descriptor.c
  libtomcrypt/src/misc/crypt/crypt_cipher_is_valid.c
  libtomcrypt/src/misc/crypt/crypt_constants.c
  libtomcrypt/src/misc/crypt/crypt_find_cipher.c
  libtomcrypt/src/misc/crypt/crypt_find_cipher_any.c
  libtomcrypt/src/misc/crypt/crypt_find_cipher_id.c
  libtomcrypt/src/misc/crypt/crypt_find_hash.c
  libtomcrypt/src/misc/crypt/crypt_find_hash_any.c
  libtomcrypt/src/misc/crypt/crypt_find_hash_id.c
  libtomcrypt/src/misc/crypt/crypt_find_hash_oid.c
  libtomcrypt/src/misc/crypt/crypt_find_prng.c
  libtomcrypt/src/misc/crypt/crypt_fsa.c
  libtomcrypt/src/misc/crypt/crypt_hash_descriptor.c
  libtomcrypt/src/misc/crypt/crypt_hash_is_valid.c
  libtomcrypt/src/misc/crypt/crypt_inits.c
  libtomcrypt/src/misc/crypt/crypt_ltc_mp_descriptor.c
  libtomcrypt/src/misc/crypt/crypt_prng_descriptor.c
  libtomcrypt/src/misc/crypt/crypt_prng_is_valid.c
  libtomcrypt/src/misc/crypt/crypt_prng_rng_descriptor.c
  libtomcrypt/src/misc/crypt/crypt_register_all_ciphers.c
  libtomcrypt/src/misc/crypt/crypt_register_all_hashes.c
  libtomcrypt/src/misc/crypt/crypt_register_all_prngs.c
  libtomcrypt/src/misc/crypt/crypt_register_cipher.c
  libtomcrypt/src/misc/crypt/crypt_register_hash.c
  libtomcrypt/src/misc/crypt/crypt_register_prng.c
  libtomcrypt/src/misc/crypt/crypt_sizes.c
  libtomcrypt/src/misc/crypt/crypt_unregister_cipher.c
  libtomcrypt/src/misc/crypt/crypt_unregister_hash.c
  libtomcrypt/src/misc/crypt/crypt_unregister_prng.c
  libtomcrypt/src/misc/error_to_string.c
  libtomcrypt/src/misc/hkdf/hkdf.c
  libtomcrypt/src/misc/hkdf/hkdf_test.c
  libtomcrypt/src/misc/mem_neq.c
  libtomcrypt/src/misc/pk_get_oid.c
  libtomcrypt/src/misc/pkcs5/pkcs_5_1.c
  libtomcrypt/src/misc/pkcs5/pkcs_5_2.c
  libtomcrypt/src/misc/pkcs5/pkcs_5_test.c
  libtomcrypt/src/misc/zeromem.c
  libtomcrypt/src/modes/cbc/cbc_decrypt.c
  libtomcrypt/src/modes/cbc/cbc_done.c
  libtomcrypt/src/modes/cbc/cbc_encrypt.c
  libtomcrypt/src/modes/cbc/cbc_getiv.c
  libtomcrypt/src/modes/cbc/cbc_setiv.c
  libtomcrypt/src/modes/cbc/cbc_start.c
  libtomcrypt/src/modes/cfb/cfb_decrypt.c
  libtomcrypt/src/modes/cfb/cfb_done.c
  libtomcrypt/src/modes/cfb/cfb_encrypt.c
  libtomcrypt/src/modes/cfb/cfb_getiv.c
  libtomcrypt/src/modes/cfb/cfb_setiv.c
  libtomcrypt/src/modes/cfb/cfb_start.c
  libtomcrypt/src/modes/ctr/ctr_decrypt.c
  libtomcrypt/src/modes/ctr/ctr_done.c
  libtomcrypt/src/modes/ctr/ctr_encrypt.c
  libtomcrypt/src/modes/ctr/ctr_getiv.c
  libtomcrypt/src/modes/ctr/ctr_setiv.c
  libtomcrypt/src/modes/ctr/ctr_start.c
  libtomcrypt/src/modes/ctr/ctr_test.c
  libtomcrypt/src/modes/ecb/ecb_decrypt.c
  libtomcrypt/src/modes/ecb/ecb_done.c
  libtomcrypt/src/modes/ecb/ecb_encrypt.c
  libtomcrypt/src/modes/ecb/ecb_start.c
  libtomcrypt/src/modes/f8/f8_decrypt.c
  libtomcrypt/src/modes/f8/f8_done.c
  libtomcrypt/src/modes/f8/f8_encrypt.c
  libtomcrypt/src/modes/f8/f8_getiv.c
  libtomcrypt/src/modes/f8/f8_setiv.c
  libtomcrypt/src/modes/f8/f8_start.c
  libtomcrypt/src/modes/f8/f8_test_mode.c
  libtomcrypt/src/modes/lrw/lrw_decrypt.c
  libtomcrypt/src/modes/lrw/lrw_done.c
  libtomcrypt/src/modes/lrw/lrw_encrypt.c
  libtomcrypt/src/modes/lrw/lrw_getiv.c
  libtomcrypt/src/modes/lrw/lrw_process.c
  libtomcrypt/src/modes/lrw/lrw_setiv.c
  libtomcrypt/src/modes/lrw/lrw_start.c
  libtomcrypt/src/modes/lrw/lrw_test.c
  libtomcrypt/src/modes/ofb/ofb_decrypt.c
  libtomcrypt/src/modes/ofb/ofb_done.c
  libtomcrypt/src/modes/ofb/ofb_encrypt.c
  libtomcrypt/src/modes/ofb/ofb_getiv.c
  libtomcrypt/src/modes/ofb/ofb_setiv.c
  libtomcrypt/src/modes/ofb/ofb_start.c
  libtomcrypt/src/modes/xts/xts_decrypt.c
  libtomcrypt/src/modes/xts/xts_done.c
  libtomcrypt/src/modes/xts/xts_encrypt.c
  libtomcrypt/src/modes/xts/xts_init.c
  libtomcrypt/src/modes/xts/xts_mult_x.c
  libtomcrypt/src/modes/xts/xts_test.c
  libtomcrypt/src/pk/asn1/der/bit/der_decode_bit_string.c
  libtomcrypt/src/pk/asn1/der/bit/der_decode_raw_bit_string.c
  libtomcrypt/src/pk/asn1/der/bit/der_encode_bit_string.c
  libtomcrypt/src/pk/asn1/der/bit/der_encode_raw_bit_string.c
  libtomcrypt/src/pk/asn1/der/bit/der_length_bit_string.c
  libtomcrypt/src/pk/asn1/der/boolean/der_decode_boolean.c
  libtomcrypt/src/pk/asn1/der/boolean/der_encode_boolean.c
  libtomcrypt/src/pk/asn1/der/boolean/der_length_boolean.c
  libtomcrypt/src/pk/asn1/der/choice/der_decode_choice.c
  libtomcrypt/src/pk/asn1/der/generalizedtime/der_decode_generalizedtime.c
  libtomcrypt/src/pk/asn1/der/generalizedtime/der_encode_generalizedtime.c
  libtomcrypt/src/pk/asn1/der/generalizedtime/der_length_generalizedtime.c
  libtomcrypt/src/pk/asn1/der/ia5/der_decode_ia5_string.c
  libtomcrypt/src/pk/asn1/der/ia5/der_encode_ia5_string.c
  libtomcrypt/src/pk/asn1/der/ia5/der_length_ia5_string.c
  libtomcrypt/src/pk/asn1/der/integer/der_decode_integer.c
  libtomcrypt/src/pk/asn1/der/integer/der_encode_integer.c
  libtomcrypt/src/pk/asn1/der/integer/der_length_integer.c
  libtomcrypt/src/pk/asn1/der/object_identifier/der_decode_object_identifier.c
  libtomcrypt/src/pk/asn1/der/object_identifier/der_encode_object_identifier.c
  libtomcrypt/src/pk/asn1/der/object_identifier/der_length_object_identifier.c
  libtomcrypt/src/pk/asn1/der/octet/der_decode_octet_string.c
  libtomcrypt/src/pk/asn1/der/octet/der_encode_octet_string.c
  libtomcrypt/src/pk/asn1/der/octet/der_length_octet_string.c
  libtomcrypt/src/pk/asn1/der/printable_string/der_decode_printable_string.c
  libtomcrypt/src/pk/asn1/der/printable_string/der_encode_printable_string.c
  libtomcrypt/src/pk/asn1/der/printable_string/der_length_printable_string.c
  libtomcrypt/src/pk/asn1/der/sequence/der_decode_sequence_ex.c
  libtomcrypt/src/pk/asn1/der/sequence/der_decode_sequence_flexi.c
  libtomcrypt/src/pk/asn1/der/sequence/der_decode_sequence_multi.c
  libtomcrypt/src/pk/asn1/der/sequence/der_decode_subject_public_key_info.c
  libtomcrypt/src/pk/asn1/der/sequence/der_encode_sequence_ex.c
  libtomcrypt/src/pk/asn1/der/sequence/der_encode_sequence_multi.c
  libtomcrypt/src/pk/asn1/der/sequence/der_encode_subject_public_key_info.c
  libtomcrypt/src/pk/asn1/der/sequence/der_length_sequence.c
  libtomcrypt/src/pk/asn1/der/sequence/der_sequence_free.c
  libtomcrypt/src/pk/asn1/der/sequence/der_sequence_shrink.c
  libtomcrypt/src/pk/asn1/der/set/der_encode_set.c
  libtomcrypt/src/pk/asn1/der/set/der_encode_setof.c
  libtomcrypt/src/pk/asn1/der/short_integer/der_decode_short_integer.c
  libtomcrypt/src/pk/asn1/der/short_integer/der_encode_short_integer.c
  libtomcrypt/src/pk/asn1/der/short_integer/der_length_short_integer.c
  libtomcrypt/src/pk/asn1/der/teletex_string/der_decode_teletex_string.c
  libtomcrypt/src/pk/asn1/der/teletex_string/der_length_teletex_string.c
  libtomcrypt/src/pk/asn1/der/utctime/der_decode_utctime.c
  libtomcrypt/src/pk/asn1/der/utctime/der_encode_utctime.c
  libtomcrypt/src/pk/asn1/der/utctime/der_length_utctime.c
  libtomcrypt/src/pk/asn1/der/utf8/der_decode_utf8_string.c
  libtomcrypt/src/pk/asn1/der/utf8/der_encode_utf8_string.c
  libtomcrypt/src/pk/asn1/der/utf8/der_length_utf8_string.c
  libtomcrypt/src/pk/dh/dh.c
  libtomcrypt/src/pk/dh/dh_check_pubkey.c
  libtomcrypt/src/pk/dh/dh_export.c
  libtomcrypt/src/pk/dh/dh_export_key.c
  libtomcrypt/src/pk/dh/dh_free.c
  libtomcrypt/src/pk/dh/dh_generate_key.c
  libtomcrypt/src/pk/dh/dh_import.c
  libtomcrypt/src/pk/dh/dh_set.c
  libtomcrypt/src/pk/dh/dh_set_pg_dhparam.c
  libtomcrypt/src/pk/dh/dh_shared_secret.c
  libtomcrypt/src/pk/dsa/dsa_decrypt_key.c
  libtomcrypt/src/pk/dsa/dsa_encrypt_key.c
  libtomcrypt/src/pk/dsa/dsa_export.c
  libtomcrypt/src/pk/dsa/dsa_free.c
  libtomcrypt/src/pk/dsa/dsa_generate_key.c
  libtomcrypt/src/pk/dsa/dsa_generate_pqg.c
  libtomcrypt/src/pk/dsa/dsa_import.c
  libtomcrypt/src/pk/dsa/dsa_make_key.c
  libtomcrypt/src/pk/dsa/dsa_set.c
  libtomcrypt/src/pk/dsa/dsa_set_pqg_dsaparam.c
  libtomcrypt/src/pk/dsa/dsa_shared_secret.c
  libtomcrypt/src/pk/dsa/dsa_sign_hash.c
  libtomcrypt/src/pk/dsa/dsa_verify_hash.c
  libtomcrypt/src/pk/dsa/dsa_verify_key.c
  libtomcrypt/src/pk/ecc/ecc.c
  libtomcrypt/src/pk/ecc/ecc_ansi_x963_export.c
  libtomcrypt/src/pk/ecc/ecc_ansi_x963_import.c
  libtomcrypt/src/pk/ecc/ecc_decrypt_key.c
  libtomcrypt/src/pk/ecc/ecc_encrypt_key.c
  libtomcrypt/src/pk/ecc/ecc_export.c
  libtomcrypt/src/pk/ecc/ecc_free.c
  libtomcrypt/src/pk/ecc/ecc_get_size.c
  libtomcrypt/src/pk/ecc/ecc_import.c
  libtomcrypt/src/pk/ecc/ecc_make_key.c
  libtomcrypt/src/pk/ecc/ecc_shared_secret.c
  libtomcrypt/src/pk/ecc/ecc_sign_hash.c
  libtomcrypt/src/pk/ecc/ecc_sizes.c
  libtomcrypt/src/pk/ecc/ecc_test.c
  libtomcrypt/src/pk/ecc/ecc_verify_hash.c
  libtomcrypt/src/pk/ecc/ltc_ecc_is_valid_idx.c
  libtomcrypt/src/pk/ecc/ltc_ecc_map.c
  libtomcrypt/src/pk/ecc/ltc_ecc_mul2add.c
  libtomcrypt/src/pk/ecc/ltc_ecc_mulmod.c
  libtomcrypt/src/pk/ecc/ltc_ecc_mulmod_timing.c
  libtomcrypt/src/pk/ecc/ltc_ecc_points.c
  libtomcrypt/src/pk/ecc/ltc_ecc_projective_add_point.c
  libtomcrypt/src/pk/ecc/ltc_ecc_projective_dbl_point.c
  libtomcrypt/src/pk/katja/katja_decrypt_key.c
  libtomcrypt/src/pk/katja/katja_encrypt_key.c
  libtomcrypt/src/pk/katja/katja_export.c
  libtomcrypt/src/pk/katja/katja_exptmod.c
  libtomcrypt/src/pk/katja/katja_free.c
  libtomcrypt/src/pk/katja/katja_import.c
  libtomcrypt/src/pk/katja/katja_make_key.c
  libtomcrypt/src/pk/pkcs1/pkcs_1_i2osp.c
  libtomcrypt/src/pk/pkcs1/pkcs_1_mgf1.c
  libtomcrypt/src/pk/pkcs1/pkcs_1_oaep_decode.c
  libtomcrypt/src/pk/pkcs1/pkcs_1_oaep_encode.c
  libtomcrypt/src/pk/pkcs1/pkcs_1_os2ip.c
  libtomcrypt/src/pk/pkcs1/pkcs_1_pss_decode.c
  libtomcrypt/src/pk/pkcs1/pkcs_1_pss_encode.c
  libtomcrypt/src/pk/pkcs1/pkcs_1_v1_5_decode.c
  libtomcrypt/src/pk/pkcs1/pkcs_1_v1_5_encode.c
  libtomcrypt/src/pk/rsa/rsa_decrypt_key.c
  libtomcrypt/src/pk/rsa/rsa_encrypt_key.c
  libtomcrypt/src/pk/rsa/rsa_export.c
  libtomcrypt/src/pk/rsa/rsa_exptmod.c
  libtomcrypt/src/pk/rsa/rsa_free.c
  libtomcrypt/src/pk/rsa/rsa_get_size.c
  libtomcrypt/src/pk/rsa/rsa_import.c
  libtomcrypt/src/pk/rsa/rsa_import_pkcs8.c
  libtomcrypt/src/pk/rsa/rsa_import_x509.c
  libtomcrypt/src/pk/rsa/rsa_make_key.c
  libtomcrypt/src/pk/rsa/rsa_set.c
  libtomcrypt/src/pk/rsa/rsa_sign_hash.c
  libtomcrypt/src/pk/rsa/rsa_sign_saltlen_get.c
  libtomcrypt/src/pk/rsa/rsa_verify_hash.c
  libtomcrypt/src/prngs/chacha20.c
  libtomcrypt/src/prngs/fortuna.c
  libtomcrypt/src/prngs/rc4.c
  libtomcrypt/src/prngs/rng_get_bytes.c
  libtomcrypt/src/prngs/rng_make_prng.c
  libtomcrypt/src/prngs/sober128.c
  libtomcrypt/src/prngs/sprng.c
  libtomcrypt/src/prngs/yarrow.c
  libtomcrypt/src/stream/chacha/chacha_crypt.c
  libtomcrypt/src/stream/chacha/chacha_done.c
  libtomcrypt/src/stream/chacha/chacha_ivctr32.c
  libtomcrypt/src/stream/chacha/chacha_ivctr64.c
  libtomcrypt/src/stream/chacha/chacha_keystream.c
  libtomcrypt/src/stream/chacha/chacha_setup.c
  libtomcrypt/src/stream/chacha/chacha_test.c
  libtomcrypt/src/stream/rc4/rc4_stream.c
  libtomcrypt/src/stream/rc4/rc4_test.c
  libtomcrypt/src/stream/sober128/sober128_stream.c
  libtomcrypt/src/stream/sober128/sober128_test.c
)


# The autotools build compiled libtomcrypt's AES a second time with
# -DENCRYPT_ONLY to get the encryption-only flavour. A shim reproduces that
# without compiling the same file twice with different flags.
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/libtomcrypt_aes_enc.c
"/* Generated: encryption-only flavour of libtomcrypt AES. */
#define ENCRYPT_ONLY
#include \"libtomcrypt/src/ciphers/aes/aes.c\"
")

add_library(tommath STATIC ${LIBTOMMATH_SOURCES})
add_dependencies(tommath dropbear_options)
target_include_directories(tommath PRIVATE ${DROPBEAR_INCLUDE_DIRS})
target_compile_definitions(tommath PRIVATE ${DROPBEAR_DEFINITIONS}
  DROPBEAR_SERVER DROPBEAR_CLIENT)
target_compile_options(tommath PRIVATE -Wno-deprecated
  -O3 -funroll-loops -fomit-frame-pointer)
set_target_properties(tommath PROPERTIES POSITION_INDEPENDENT_CODE ON)

add_library(tomcrypt STATIC ${LIBTOMCRYPT_SOURCES}
  ${CMAKE_CURRENT_BINARY_DIR}/libtomcrypt_aes_enc.c)
add_dependencies(tomcrypt dropbear_options)
target_include_directories(tomcrypt PRIVATE ${DROPBEAR_INCLUDE_DIRS})
target_compile_definitions(tomcrypt PRIVATE ${DROPBEAR_DEFINITIONS} LTC_SOURCE
  DROPBEAR_SERVER DROPBEAR_CLIENT)
set_target_properties(tomcrypt PROPERTIES POSITION_INDEPENDENT_CODE ON)

# --------------------------------------------------------------- binaries ---

set(DROPBEAR_COMMON_SOURCES
  src/dbutil.c
  src/buffer.c
  src/dbhelpers.c
  src/dss.c
  src/bignum.c
  src/signkey.c
  src/rsa.c
  src/dbrandom.c
  src/queue.c
  src/atomicio.c
  src/compat.c
  src/fake-rfc2553.c
  src/ltc_prng.c
  src/ecc.c
  src/ecdsa.c
  src/sk-ecdsa.c
  src/crypto_desc.c
  src/curve25519.c
  src/ed25519.c
  src/sk-ed25519.c
  src/dbmalloc.c
  src/dbctype.c
  src/gensignkey.c
  src/gendss.c
  src/genrsa.c
  src/gened25519.c
)

set(DROPBEAR_CLISVR_SOURCES
  src/common-session.c
  src/packet.c
  src/common-algo.c
  src/common-kex.c
  src/common-channel.c
  src/common-chansession.c
  src/termcodes.c
  src/loginrec.c
  src/tcp-accept.c
  src/listener.c
  src/process-packet.c
  src/dh_groups.c
  src/common-runopts.c
  src/circbuffer.c
  src/list.c
  src/netio.c
  src/chachapoly.c
  src/gcm.c
  src/kex-x25519.c
  src/kex-dh.c
  src/kex-ecdh.c
  src/kex-pqhybrid.c
  src/sntrup761.c
  src/mlkem768.c
)

set(DROPBEAR_SVR_SOURCES
  src/svr-kex.c
  src/svr-auth.c
  src/sshpty.c
  src/svr-authpasswd.c
  src/svr-authpubkey.c
  src/svr-authpubkeyoptions.c
  src/svr-session.c
  src/svr-service.c
  src/svr-chansession.c
  src/svr-runopts.c
  src/svr-agentfwd.c
  src/svr-main.c
  src/svr-x11fwd.c
  src/svr-forward.c
  src/svr-tcpfwd.c
  src/svr-streamfwd.c
  src/svr-authpam.c
)

set(DROPBEAR_CLI_SOURCES
  src/cli-main.c
  src/cli-auth.c
  src/cli-authpasswd.c
  src/cli-kex.c
  src/cli-session.c
  src/cli-runopts.c
  src/cli-chansession.c
  src/cli-authpubkey.c
  src/cli-tcpfwd.c
  src/cli-channel.c
  src/cli-authinteract.c
  src/cli-agentfwd.c
  src/cli-readconf.c
)

set(DROPBEAR_KEY_SOURCES
  src/dropbearkey.c
)

set(DROPBEAR_CONVERT_SOURCES
  src/dropbearconvert.c
  src/keyimport.c
  src/signkey_ossh.c
)


function(dropbear_program name)
  add_executable(${name} ${ARGN})
  add_dependencies(${name} dropbear_options)
  target_include_directories(${name} PRIVATE ${DROPBEAR_INCLUDE_DIRS})
  target_compile_definitions(${name} PRIVATE ${DROPBEAR_DEFINITIONS})
  target_compile_options(${name} PRIVATE ${DROPBEAR_C_FLAGS})
  target_link_options(${name} PRIVATE ${DROPBEAR_LINK_FLAGS})
  target_link_libraries(${name} PRIVATE tomcrypt tommath ${DROPBEAR_ZLIB_TARGET})
endfunction()

dropbear_program(dropbear
  ${DROPBEAR_COMMON_SOURCES} ${DROPBEAR_CLISVR_SOURCES} ${DROPBEAR_SVR_SOURCES})
target_compile_definitions(dropbear PRIVATE DROPBEAR_SERVER)
target_link_libraries(dropbear PRIVATE ${DROPBEAR_CRYPT_TARGET}
  ${DROPBEAR_UTIL_TARGET} ${DROPBEAR_PAM_TARGET})

dropbear_program(dbclient
  ${DROPBEAR_COMMON_SOURCES} ${DROPBEAR_CLISVR_SOURCES} ${DROPBEAR_CLI_SOURCES})
target_compile_definitions(dbclient PRIVATE DROPBEAR_CLIENT)
target_link_libraries(dbclient PRIVATE ${DROPBEAR_UTIL_TARGET})

dropbear_program(dropbearkey
  ${DROPBEAR_COMMON_SOURCES} ${DROPBEAR_KEY_SOURCES})

dropbear_program(dropbearconvert
  ${DROPBEAR_COMMON_SOURCES} ${DROPBEAR_CONVERT_SOURCES})

# ------------------------------------------- embeddable server library ---

# The server objects compiled for embedding: DROPBEAR_MULTI with
# DBMULTI_dropbear makes svr-main.c export dropbear_main() instead of main(),
# so a host program (for example a sandbox init) can link this library and
# run the SSH server in-process. Bundled libtomcrypt/libtommath are linked in.
add_library(dropbear_server STATIC
  ${DROPBEAR_COMMON_SOURCES} ${DROPBEAR_CLISVR_SOURCES} ${DROPBEAR_SVR_SOURCES})
add_dependencies(dropbear_server dropbear_options)
target_include_directories(dropbear_server PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/include ${DROPBEAR_INCLUDE_DIRS})
target_compile_definitions(dropbear_server PRIVATE ${DROPBEAR_DEFINITIONS}
  DROPBEAR_SERVER DROPBEAR_MULTI=1 DBMULTI_dropbear=1)
target_compile_options(dropbear_server PRIVATE ${DROPBEAR_C_FLAGS})
target_link_libraries(dropbear_server PUBLIC tomcrypt tommath
  ${DROPBEAR_ZLIB_TARGET} ${DROPBEAR_CRYPT_TARGET} ${DROPBEAR_UTIL_TARGET}
  ${DROPBEAR_PAM_TARGET})

install(TARGETS dropbear_server ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(FILES include/dropbear_server.h
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

install(TARGETS dropbear dbclient dropbearkey dropbearconvert
  RUNTIME DESTINATION ${CMAKE_INSTALL_SBINDIR})
install(FILES
  manpages/dropbear.8
  manpages/dropbearkey.1
  manpages/dropbearconvert.1
  DESTINATION ${CMAKE_INSTALL_MANDIR}/man8)
install(FILES manpages/dbclient.1 DESTINATION ${CMAKE_INSTALL_MANDIR}/man1)
