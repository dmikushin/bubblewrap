/* Entry point for embedding the Dropbear SSH server into another program,
 * for example the init process of a sandbox.
 *
 * Link against the dropbear_server static library, which contains the server
 * objects plus the bundled libtomcrypt and libtommath. The library is built
 * with DROPBEAR_MULTI=1 and DBMULTI_dropbear=1, so the server object file
 * exports dropbear_main() instead of defining main().
 */
#ifndef DROPBEAR_SERVER_H
#define DROPBEAR_SERVER_H

#ifdef __cplusplus
extern "C" {
#endif

/* Runs the SSH server in this process.
 *
 * argc/argv are parsed exactly like the dropbear(8) command line, so the
 * caller passes its own option arguments, for example
 *   argv = {"sshd", "-F", "-E", "-s", "-p", "127.0.0.1:2222",
 *           "-r", "/path/to/hostkey"}
 * multipath is the path of a multi-call binary for -R re-exec, or NULL.
 *
 * The server does not return: it listens, forks a child process for each
 * connection and reaps those children from its own SIGCHLD handler.
 */
int dropbear_main(int argc, char **argv, const char *multipath);

#ifdef __cplusplus
}
#endif

#endif /* DROPBEAR_SERVER_H */
