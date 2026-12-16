// SPDX-License-Identifier: GPL-3.0-or-later

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern int issetugid(void);

static int setid_child(void) {
	int tainted = issetugid();
	printf("setid-child issetugid=%d\n", tainted);
	assert(tainted == 1);
	_exit(0);
}

int main(int argc, char** argv) {
	if (argc > 1 && strcmp(argv[1], "setid-child") == 0) return setid_child();

	int tainted = issetugid();
	printf("issetugid=%d\n", tainted);
	assert(tainted == 0);

	// The guest test runner starts as root. Mark this on-disk test binary setuid, then
	// fork/exec it: ikernel's exec path must mark the child tainted.
	if (geteuid() == 0 && argc > 0 && argv[0][0] == '/') {
		if (chmod(argv[0], 04755) != 0) {
			perror("chmod setuid test binary");
			return 1;
		}
		pid_t pid = fork();
		if (pid < 0) {
			perror("fork");
			return 1;
		}
		if (pid == 0) {
			execl(argv[0], argv[0], "setid-child", (char*)NULL);
			perror("execl setid-child");
			_exit(127);
		}
		int status = 0;
		if (waitpid(pid, &status, 0) < 0) {
			perror("waitpid");
			return 1;
		}
		if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
			printf("setid child failed status=%d\n", status);
			return 1;
		}
	}

	printf("done\n");
	return 0;
}
