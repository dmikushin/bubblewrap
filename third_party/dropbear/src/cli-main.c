/*
 * Dropbear - a SSH2 server
 * SSH client implementation
 * 
 * Copyright (c) 2002,2003 Matt Johnston
 * Copyright (c) 2004 by Mihnea Stoenescu
 * All rights reserved.
 * 
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 * 
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 * 
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE. */

#include "includes.h"
#include "dbutil.h"
#include "runopts.h"
#include "session.h"
#include "dbrandom.h"
#include "crypto_desc.h"
#include "netio.h"
#include "fuzz.h"
#if DROPBEAR_CLI_SRUN
#include "forward.h"
#include "list.h"
#endif

#if DROPBEAR_CLI_PROXYCMD
static void cli_proxy_cmd(int *sock_in, int *sock_out, pid_t *pid_out);
static void kill_proxy_sighandler(int signo);
#endif
#if DROPBEAR_CLI_SRUN
static int cli_srun_session(void);
#endif

#if defined(DBMULTI_dbclient) || !DROPBEAR_MULTI
#if defined(DBMULTI_dbclient) && DROPBEAR_MULTI
int cli_main(int argc, char ** argv) {
#else
int main(int argc, char ** argv) {
#endif

	int sock_in, sock_out;
	struct dropbear_progress_connection *progress = NULL;
	pid_t proxy_cmd_pid = 0;

	_dropbear_exit = cli_dropbear_exit;
	_dropbear_log = cli_dropbear_log;

	disallow_core();

	seedrandom();
	crypto_init();

	cli_getopts(argc, argv);

#ifndef DISABLE_SYSLOG
	if (opts.usingsyslog) {
		startsyslog("dbclient");
	}
#endif

        if (cli_opts.bind_address) {
		DEBUG1(("connect to: user=%s host=%s/%s bind_address=%s:%s", cli_opts.username,
			cli_opts.remotehost, cli_opts.remoteport, cli_opts.bind_address, cli_opts.bind_port))
	} else {
		DEBUG1(("connect to: user=%s host=%s/%s",cli_opts.username,cli_opts.remotehost,cli_opts.remoteport))
	}

	if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
		dropbear_exit("signal() error");
	}

#if DROPBEAR_CLI_SRUN
	if (cli_opts.srun_jobid) {
		return cli_srun_session();
		/* not reached */
	}
#endif
#if DROPBEAR_CLI_PROXYCMD
	if (cli_opts.proxycmd
#if DROPBEAR_CLI_MULTIHOP
		|| cli_opts.proxyexec
#endif
	) {
		cli_proxy_cmd(&sock_in, &sock_out, &proxy_cmd_pid);
		if (signal(SIGINT, kill_proxy_sighandler) == SIG_ERR ||
			signal(SIGTERM, kill_proxy_sighandler) == SIG_ERR ||
			signal(SIGHUP, kill_proxy_sighandler) == SIG_ERR) {
			dropbear_exit("signal() error");
		}
	} else
#endif
	{
		progress = connect_remote(cli_opts.remotehost, cli_opts.remoteport,
			cli_connected, &ses, cli_opts.bind_address, cli_opts.bind_port,
			DROPBEAR_PRIO_LOWDELAY);
		sock_in = sock_out = -1;
	}

	cli_session(sock_in, sock_out, progress, proxy_cmd_pid);

	/* not reached */
	return -1;
}
#endif /* DBMULTI stuff */

#if DROPBEAR_CLI_PROXYCMD
static void shell_proxy_cmd(const void *user_data_cmd) {
	const char *cmd = user_data_cmd;
	char *usershell;

	usershell = m_strdup(get_user_shell());
	run_shell_command(cmd, ses.maxfd, usershell);
	dropbear_exit("Failed to run '%s'\n", cmd);
}

#if DROPBEAR_CLI_MULTIHOP
static void exec_proxy_cmd(const void *unused) {
	(void)unused;
	run_command(cli_opts.proxyexec[0], cli_opts.proxyexec, ses.maxfd);
	dropbear_exit("Failed to run '%s'\n", cli_opts.proxyexec[0]);
}
#endif

static void cli_proxy_cmd(int *sock_in, int *sock_out, pid_t *pid_out) {
	char * cmd_arg = NULL;
	void (*exec_fn)(const void *user_data) = NULL;
	int ret;

	/* exactly one of cli_opts.proxycmd or cli_opts.proxyexec should be set */

	/* File descriptor "-j &3" */
	if (cli_opts.proxycmd && *cli_opts.proxycmd == '&') {
		char *p = cli_opts.proxycmd + 1;
		int sock = strtoul(p, &p, 10);
		/* must be a single number, and not stdin/stdout/stderr */
		if (sock > 2 && sock < 1024 && *p == '\0') {
			*sock_in = sock;
			*sock_out = sock;
			goto cleanup;
		}
	}

	if (cli_opts.proxycmd) {
		/* Normal proxycommand */
		size_t shell_cmdlen;
		/* So that spawn_command knows which shell to run */
		fill_passwd(cli_opts.own_user);

		shell_cmdlen = strlen(cli_opts.proxycmd) + 6; /* "exec " + command + '\0' */
		cmd_arg = m_malloc(shell_cmdlen);
		snprintf(cmd_arg, shell_cmdlen, "exec %s", cli_opts.proxycmd);
		exec_fn = shell_proxy_cmd;
#if DROPBEAR_CLI_MULTIHOP
	} else {
		/* No shell */
		exec_fn = exec_proxy_cmd;
#endif
	}

	ret = spawn_command(exec_fn, cmd_arg, sock_out, sock_in, NULL, pid_out);
	if (ret == DROPBEAR_FAILURE) {
		dropbear_exit("Failed running proxy command");
		*sock_in = *sock_out = -1;
	}

cleanup:
	m_free(cli_opts.proxycmd);
	m_free(cmd_arg);
#if DROPBEAR_CLI_MULTIHOP
	if (cli_opts.proxyexec) {
		char **a = NULL;
		for (a = cli_opts.proxyexec; *a; a++) {
			m_free_direct(*a);
		}
		m_free(cli_opts.proxyexec);
	}
#endif
}

static void kill_proxy_sighandler(int UNUSED(signo)) {
	kill_proxy_command();
	_exit(1);
}

#endif /* DROPBEAR_CLI_PROXYCMD */

#if DROPBEAR_CLI_SRUN

static void relay_fds(int fd1, int fd2);

/* Resolve hostname for a SLURM job via squeue */
static char *srun_resolve_hostname(const char *jobid) {
	char sqcmd[256];
	char buf[256];
	FILE *fp;
	size_t len;

	snprintf(sqcmd, sizeof(sqcmd),
		"squeue --noheader -j %s -o %%N 2>/dev/null", jobid);
	fp = popen(sqcmd, "r");
	if (!fp) {
		dropbear_exit("Failed to run squeue");
	}
	if (fgets(buf, sizeof(buf), fp) == NULL) {
		pclose(fp);
		dropbear_exit("SLURM job %s not found or not running", jobid);
	}
	pclose(fp);

	len = strlen(buf);
	while (len > 0 && (buf[len-1] == '\n' || buf[len-1] == '\r'
			|| buf[len-1] == ' ')) {
		buf[--len] = '\0';
	}
	if (len == 0) {
		dropbear_exit("SLURM job %s has no assigned node (pending?)", jobid);
	}
	return m_strdup(buf);
}

/* TCP relay: accept connections on listen_fd, relay each to
 * the Unix socket at agent_path. Runs until killed. */
static void agent_relay_loop(int listen_fd, const char *agent_path) {
	/* Detach from terminal signals — parent will kill us */
	signal(SIGINT, SIG_IGN);
	signal(SIGHUP, SIG_IGN);

	for (;;) {
		int client_fd, agent_fd;
		struct sockaddr_un addr;

		client_fd = accept(listen_fd, NULL, NULL);
		if (client_fd < 0) break;

		/* Connect to local SSH agent */
		agent_fd = socket(AF_UNIX, SOCK_STREAM, 0);
		if (agent_fd < 0) {
			close(client_fd);
			continue;
		}
		memset(&addr, 0, sizeof(addr));
		addr.sun_family = AF_UNIX;
		strlcpy(addr.sun_path, agent_path, sizeof(addr.sun_path));
		if (connect(agent_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
			close(agent_fd);
			close(client_fd);
			continue;
		}

		/* Fork a relay for this connection */
		if (fork() == 0) {
			close(listen_fd);
			relay_fds(client_fd, agent_fd);
			close(client_fd);
			close(agent_fd);
			_exit(0);
		}
		close(client_fd);
		close(agent_fd);
	}
}

/* Start a TCP-to-agent relay. Returns the TCP port number.
 * The relay runs in a forked child; its pid is stored in *relay_pid. */
static int start_agent_relay(pid_t *relay_pid) {
	const char *agent_path = getenv("SSH_AUTH_SOCK");
	int listen_fd;
	struct sockaddr_in sin;
	socklen_t addrlen;
	pid_t pid;

	if (!agent_path || agent_path[0] == '\0') {
		dropbear_exit("-A requires SSH_AUTH_SOCK to be set");
	}

	listen_fd = socket(AF_INET, SOCK_STREAM, 0);
	if (listen_fd < 0) {
		dropbear_exit("socket(): %s", strerror(errno));
	}

	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_addr.s_addr = htonl(INADDR_ANY);
	sin.sin_port = 0; /* kernel picks a free port */

	if (bind(listen_fd, (struct sockaddr *)&sin, sizeof(sin)) < 0) {
		dropbear_exit("bind(): %s", strerror(errno));
	}
	if (listen(listen_fd, 8) < 0) {
		dropbear_exit("listen(): %s", strerror(errno));
	}

	addrlen = sizeof(sin);
	getsockname(listen_fd, (struct sockaddr *)&sin, &addrlen);

	pid = fork();
	if (pid < 0) {
		dropbear_exit("fork(): %s", strerror(errno));
	}
	if (pid == 0) {
		/* Child: run relay */
		agent_relay_loop(listen_fd, agent_path);
		_exit(0);
	}
	close(listen_fd);
	*relay_pid = pid;
	return ntohs(sin.sin_port);
}

/* Bidirectional relay between two fds. Used by forwarding helpers. */
static void relay_fds(int fd1, int fd2) {
	fd_set rfds;
	int maxfd = (fd1 > fd2) ? fd1 : fd2;
	for (;;) {
		char buf[16384];
		ssize_t n;
		FD_ZERO(&rfds);
		FD_SET(fd1, &rfds);
		FD_SET(fd2, &rfds);
		if (select(maxfd + 1, &rfds, NULL, NULL, NULL) <= 0) break;
		if (FD_ISSET(fd1, &rfds)) {
			n = read(fd1, buf, sizeof(buf));
			if (n <= 0) break;
			if (write(fd2, buf, n) != n) break;
		}
		if (FD_ISSET(fd2, &rfds)) {
			n = read(fd2, buf, sizeof(buf));
			if (n <= 0) break;
			if (write(fd1, buf, n) != n) break;
		}
	}
}

#if DROPBEAR_CLI_LOCALTCPFWD
/* Start a TCP relay for local forwarding (-L lport:rhost:rport).
 * Listens on lport (login node), relays connections to a random TCP port
 * which will be connected back from compute node socat.
 * Returns the relay port; pid stored in *relay_pid. */
static int start_local_relay(unsigned int listenport, pid_t *relay_pid) {
	int listen_fd, relay_fd;
	struct sockaddr_in sin, relay_sin;
	socklen_t addrlen;
	pid_t pid;
	int val = 1;

	/* Local listen socket (user-facing) */
	listen_fd = socket(AF_INET, SOCK_STREAM, 0);
	if (listen_fd < 0) dropbear_exit("socket(): %s", strerror(errno));
	setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &val, sizeof(val));

	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	sin.sin_port = htons(listenport);

	if (bind(listen_fd, (struct sockaddr *)&sin, sizeof(sin)) < 0) {
		dropbear_exit("-L bind port %u: %s", listenport, strerror(errno));
	}
	if (listen(listen_fd, 8) < 0) {
		dropbear_exit("listen(): %s", strerror(errno));
	}

	/* Relay socket (compute-node socat connects here) */
	relay_fd = socket(AF_INET, SOCK_STREAM, 0);
	if (relay_fd < 0) dropbear_exit("socket(): %s", strerror(errno));

	memset(&relay_sin, 0, sizeof(relay_sin));
	relay_sin.sin_family = AF_INET;
	relay_sin.sin_addr.s_addr = htonl(INADDR_ANY);
	relay_sin.sin_port = 0;

	if (bind(relay_fd, (struct sockaddr *)&relay_sin, sizeof(relay_sin)) < 0) {
		dropbear_exit("bind(): %s", strerror(errno));
	}
	if (listen(relay_fd, 8) < 0) {
		dropbear_exit("listen(): %s", strerror(errno));
	}

	addrlen = sizeof(relay_sin);
	getsockname(relay_fd, (struct sockaddr *)&relay_sin, &addrlen);

	pid = fork();
	if (pid < 0) dropbear_exit("fork(): %s", strerror(errno));
	if (pid == 0) {
		/* Child: accept from both listen_fd (local clients) and
		 * relay_fd (compute socat). Pair them up. */
		signal(SIGINT, SIG_IGN);
		signal(SIGHUP, SIG_IGN);
		signal(SIGCHLD, SIG_IGN);

		for (;;) {
			int client_fd, remote_fd;
			fd_set rfds;
			int maxfd = (listen_fd > relay_fd) ? listen_fd : relay_fd;

			/* Wait for connections from either side */
			FD_ZERO(&rfds);
			FD_SET(listen_fd, &rfds);
			FD_SET(relay_fd, &rfds);
			if (select(maxfd + 1, &rfds, NULL, NULL, NULL) <= 0) break;

			/* Accept whichever came first, then wait for the other */
			if (FD_ISSET(relay_fd, &rfds)) {
				remote_fd = accept(relay_fd, NULL, NULL);
				if (remote_fd < 0) break;
				client_fd = accept(listen_fd, NULL, NULL);
				if (client_fd < 0) { close(remote_fd); break; }
			} else {
				client_fd = accept(listen_fd, NULL, NULL);
				if (client_fd < 0) break;
				remote_fd = accept(relay_fd, NULL, NULL);
				if (remote_fd < 0) { close(client_fd); break; }
			}

			if (fork() == 0) {
				close(listen_fd);
				close(relay_fd);
				relay_fds(client_fd, remote_fd);
				close(client_fd);
				close(remote_fd);
				_exit(0);
			}
			close(client_fd);
			close(remote_fd);
		}
		_exit(0);
	}
	close(listen_fd);
	close(relay_fd);
	*relay_pid = pid;
	return ntohs(relay_sin.sin_port);
}
#endif /* DROPBEAR_CLI_LOCALTCPFWD */

#if DROPBEAR_CLI_REMOTETCPFWD
/* Start a TCP relay for reverse forwarding (-R rport:lhost:lport).
 * Listens on a random TCP port, relays each connection to lhost:lport.
 * Returns the relay port; pid stored in *relay_pid. */
static int start_reverse_relay(const char *connectaddr,
		unsigned int connectport, pid_t *relay_pid) {
	int listen_fd;
	struct sockaddr_in sin;
	socklen_t addrlen;
	pid_t pid;

	listen_fd = socket(AF_INET, SOCK_STREAM, 0);
	if (listen_fd < 0) {
		dropbear_exit("socket(): %s", strerror(errno));
	}

	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_addr.s_addr = htonl(INADDR_ANY);
	sin.sin_port = 0;

	if (bind(listen_fd, (struct sockaddr *)&sin, sizeof(sin)) < 0) {
		dropbear_exit("bind(): %s", strerror(errno));
	}
	if (listen(listen_fd, 8) < 0) {
		dropbear_exit("listen(): %s", strerror(errno));
	}

	addrlen = sizeof(sin);
	getsockname(listen_fd, (struct sockaddr *)&sin, &addrlen);

	pid = fork();
	if (pid < 0) dropbear_exit("fork(): %s", strerror(errno));
	if (pid == 0) {
		signal(SIGINT, SIG_IGN);
		signal(SIGHUP, SIG_IGN);
		signal(SIGCHLD, SIG_IGN);

		for (;;) {
			int client_fd, target_fd;
			struct sockaddr_in target;
			struct hostent *he;

			client_fd = accept(listen_fd, NULL, NULL);
			if (client_fd < 0) break;

			if (fork() == 0) {
				close(listen_fd);
				target_fd = socket(AF_INET, SOCK_STREAM, 0);
				if (target_fd < 0) _exit(1);

				memset(&target, 0, sizeof(target));
				target.sin_family = AF_INET;
				target.sin_port = htons(connectport);
				he = gethostbyname(connectaddr);
				if (he && he->h_addr) {
					memcpy(&target.sin_addr, he->h_addr, he->h_length);
				} else {
					target.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
				}

				if (connect(target_fd, (struct sockaddr *)&target,
						sizeof(target)) < 0) {
					close(target_fd);
					close(client_fd);
					_exit(1);
				}
				relay_fds(client_fd, target_fd);
				close(client_fd);
				close(target_fd);
				_exit(0);
			}
			close(client_fd);
		}
		_exit(0);
	}
	close(listen_fd);
	*relay_pid = pid;
	return ntohs(sin.sin_port);
}
#endif /* DROPBEAR_CLI_REMOTETCPFWD */

/* Direct srun session — bypasses SSH entirely.
 * Execs srun which provides stdin/stdout/stderr + pty to the remote node.
 * Mirrors dropbear's execchild() logic: resolves user shell from passwd,
 * uses login-shell convention, sets HOME/SHELL/USER env. */
static int cli_srun_session(void) {
	char *hostname;
	const char *cmd;
	struct passwd *pw;
	const char *usershell;
	pid_t agent_pid = 0;
	int agent_port = 0;
	char local_hostname[256];
	pid_t bg_pids[64];
	int n_bg_pids = 0;

	/* Validate job ID is numeric */
	{
		const char *p;
		for (p = cli_opts.srun_jobid; *p; p++) {
			if (*p < '0' || *p > '9') {
				dropbear_exit("Invalid SLURM job ID '%s' (must be numeric)",
					cli_opts.srun_jobid);
			}
		}
		if (p == cli_opts.srun_jobid) {
			dropbear_exit("Empty SLURM job ID");
		}
	}

	/* Resolve hostname from job ID */
	hostname = srun_resolve_hostname(cli_opts.srun_jobid);
	fprintf(stderr, "srun: job %s on %s\n", cli_opts.srun_jobid, hostname);

	/* Determine user shell — same logic as get_user_shell() / fill_passwd() */
	pw = getpwuid(getuid());
	if (!pw) {
		dropbear_exit("Cannot determine current user");
	}

	/* Respect container overrides, then pw_shell, then /bin/sh */
	usershell = getenv("SINGULARITY_SHELL");
	if (!usershell) {
		usershell = getenv("DOCKER_SHELL");
	}
	if (!usershell || usershell[0] == '\0') {
		usershell = (pw->pw_shell && pw->pw_shell[0] != '\0')
			? pw->pw_shell : "/bin/sh";
	}

	/* Determine if we need a wrapper (agent fwd, reverse fwd, or local fwd) */
	int need_wrapper = 0;

	if (gethostname(local_hostname, sizeof(local_hostname)) < 0) {
		local_hostname[0] = '\0';
	}

#if DROPBEAR_CLI_AGENTFWD
	if (cli_opts.agent_fwd) {
		agent_port = start_agent_relay(&agent_pid);
		bg_pids[n_bg_pids++] = agent_pid;
		fprintf(stderr, "srun: agent forwarding via %s:%d\n",
			local_hostname, agent_port);
		need_wrapper = 1;
	}
#endif

	/* Forwarding info for the remote wrapper script */
	typedef struct {
		unsigned int listen_port; /* port to listen on (remote for -L, remote for -R) */
		int relay_port;           /* TCP relay port on login node */
		const char *connect_addr; /* target address (for -L: rhost) */
		unsigned int connect_port;/* target port (for -L: rport) */
	} fwd_info;
	fwd_info lfwds[32]; /* local forwards */
	int n_lfwds = 0;
	fwd_info rfwds[32]; /* reverse forwards */
	int n_rfwds = 0;

#if DROPBEAR_CLI_LOCALTCPFWD
	/* Local forwarding (-L lport:rhost:rport):
	 * Login node: relay accepts local clients on lport, pairs with
	 * compute-side connections on a relay port.
	 * Compute node: loop connecting to relay port AND to rhost:rport. */
	{
		m_list_elem *iter;
		for (iter = cli_opts.localfwds->first;
				iter && n_lfwds < 32; iter = iter->next) {
			struct TCPFwdEntry *fwd = (struct TCPFwdEntry *)iter->item;
			pid_t lpid;
			int lrport = start_local_relay(fwd->listenport, &lpid);
			bg_pids[n_bg_pids++] = lpid;
			lfwds[n_lfwds].relay_port = lrport;
			lfwds[n_lfwds].connect_addr = fwd->connectaddr;
			lfwds[n_lfwds].connect_port = fwd->connectport;
			n_lfwds++;
			fprintf(stderr, "srun: local forward %u -> %s:%u\n",
				fwd->listenport, fwd->connectaddr, fwd->connectport);
			need_wrapper = 1;
		}
	}
#endif

#if DROPBEAR_CLI_REMOTETCPFWD
	{
		m_list_elem *iter;
		for (iter = cli_opts.remotefwds->first;
				iter && n_rfwds < 32; iter = iter->next) {
			struct TCPFwdEntry *fwd = (struct TCPFwdEntry *)iter->item;
			pid_t rpid;
			int rport = start_reverse_relay(fwd->connectaddr,
				fwd->connectport, &rpid);
			bg_pids[n_bg_pids++] = rpid;
			rfwds[n_rfwds].listen_port = fwd->listenport;
			rfwds[n_rfwds].relay_port = rport;
			n_rfwds++;
			fprintf(stderr, "srun: reverse forward %u -> %s:%u\n",
				fwd->listenport, fwd->connectaddr, fwd->connectport);
			need_wrapper = 1;
		}
	}
#endif

	cmd = cli_opts.cmd;

	/* Build argv: srun --jobid=<id> [srun_args...] [--pty] <shell>|bash -c <wrapper> */
	{
		int nargs = cli_opts.srun_nargs;
		int max_argv = 4 + nargs + 8;
		char **av = (char **)m_malloc(max_argv * sizeof(char *));
		int ac = 0;

		av[ac++] = "srun";
		av[ac++] = "--jobid";
		av[ac++] = (char *)cli_opts.srun_jobid;

		{
			int k;
			for (k = 0; k < nargs; k++) {
				av[ac++] = cli_opts.srun_args[k];
			}
		}

		if (need_wrapper) {
			/* Build a wrapper script that sets up socat relays
			 * on the remote side before running the user's shell/cmd. */
			char wrapper[16384];
			char inner_cmd[8192];
			int wpos = 0;

			if (cmd == NULL && !cli_opts.no_cmd) {
				snprintf(inner_cmd, sizeof(inner_cmd),
					"exec %s --login", usershell);
			} else if (cmd) {
				snprintf(inner_cmd, sizeof(inner_cmd),
					"exec %s -c '%s'", usershell, cmd);
			} else {
				dropbear_exit("-N (no command) not supported with -S");
			}

			wrapper[0] = '\0';
			wpos += snprintf(wrapper + wpos, sizeof(wrapper) - wpos,
				"_pids=''; trap 'kill $_pids 2>/dev/null' EXIT; ");

#if DROPBEAR_CLI_AGENTFWD
			if (cli_opts.agent_fwd) {
				wpos += snprintf(wrapper + wpos, sizeof(wrapper) - wpos,
					"_as=/tmp/.ssh-agent-fwd-$$; "
					"socat UNIX-LISTEN:$_as,fork TCP:%s:%d & "
					"_pids=\"$_pids $!\"; "
					"export SSH_AUTH_SOCK=$_as; ",
					local_hostname, agent_port);
			}
#endif

#if DROPBEAR_CLI_REMOTETCPFWD
			{
				int ri;
				for (ri = 0; ri < n_rfwds; ri++) {
					wpos += snprintf(wrapper + wpos, sizeof(wrapper) - wpos,
						"socat TCP-LISTEN:%u,fork,reuseaddr TCP:%s:%d & "
						"_pids=\"$_pids $!\"; ",
						rfwds[ri].listen_port,
						local_hostname, rfwds[ri].relay_port);
				}
			}
#endif

#if DROPBEAR_CLI_LOCALTCPFWD
			/* Local forwards: on compute, loop connecting to the login
			 * relay, then to the target. Uses socat EXEC to ensure
			 * the relay connection is established before the target. */
			{
				int li;
				for (li = 0; li < n_lfwds; li++) {
					wpos += snprintf(wrapper + wpos, sizeof(wrapper) - wpos,
						"while true; do "
						"socat TCP:%s:%d EXEC:'socat STDIO TCP\\:%s\\:%u' 2>/dev/null; "
						"sleep 0.2; "
						"done & "
						"_pids=\"$_pids $!\"; ",
						local_hostname, lfwds[li].relay_port,
						lfwds[li].connect_addr, lfwds[li].connect_port);
				}
			}
#endif
			wpos += snprintf(wrapper + wpos, sizeof(wrapper) - wpos,
				"sleep 0.1; %s", inner_cmd);

			if (cmd == NULL && !cli_opts.no_cmd) {
				av[ac++] = "--pty";
			}
			av[ac++] = "bash";
			av[ac++] = "-c";
			av[ac++] = m_strdup(wrapper);
		} else {
			if (cmd == NULL && !cli_opts.no_cmd) {
				av[ac++] = "--pty";
				av[ac++] = (char *)usershell;
				av[ac++] = "--login";
			} else if (cmd) {
				av[ac++] = (char *)usershell;
				av[ac++] = "-c";
				av[ac++] = (char *)cmd;
			} else {
				dropbear_exit("-N (no command) not supported with -S");
			}
		}
		av[ac] = NULL;

		if (n_bg_pids > 0) {
			/* Fork so parent can clean up background processes */
			pid_t srun_pid = fork();
			if (srun_pid < 0) {
				dropbear_exit("fork(): %s", strerror(errno));
			}
			if (srun_pid == 0) {
				execvp("srun", av);
				_exit(127);
			}
			{
				int status, i;
				waitpid(srun_pid, &status, 0);
				for (i = 0; i < n_bg_pids; i++) {
					kill(bg_pids[i], SIGTERM);
				}
				for (i = 0; i < n_bg_pids; i++) {
					waitpid(bg_pids[i], NULL, 0);
				}
				m_free(hostname);
				return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
			}
		}

		execvp("srun", av);
		dropbear_exit("Failed to exec srun: %s", strerror(errno));
	}

	m_free(hostname);
	return 1;
}

#endif /* DROPBEAR_CLI_SRUN */
