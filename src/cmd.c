// SPDX-License-Identifier: BSD-3-Clause

#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "cmd.h"
#include "utils.h"

#define READ        0
#define WRITE       1
#define BUFFER    256

static bool handle_output_redirection(const simple_command_t *s, int *fd_out)
{
	if (s->out != NULL) {
		int flags = O_WRONLY | O_CREAT | (s->io_flags & IO_OUT_APPEND ? O_APPEND : O_TRUNC);
		*fd_out = open(s->out->string, flags, 0644);
		if (*fd_out < 0) {
			perror("open output");
			return false;
		}
		dup2(*fd_out, STDOUT_FILENO);
	}
	return true;
}

static bool handle_error_redirection(const simple_command_t *s, int *fd_err)
{
	if (s->err != NULL) {
		int flags = O_WRONLY | O_CREAT | (s->io_flags & IO_ERR_APPEND ? O_APPEND : O_TRUNC);
		*fd_err = open(s->err->string, flags, 0644);
		if (*fd_err < 0) {
			perror("open error");
			return false;
		}
		dup2(*fd_err, STDERR_FILENO);
	}
	return true;
}


/**
 * Internal change-directory command.
 */
static bool shell_cd(word_t *dir)
{
	if (dir == NULL || dir->string == NULL)
		return true;

	char path[BUFFER] = {0};
	word_t *current_part = dir;

	while (current_part != NULL) {
		strncat(path, current_part->string, sizeof(path) - strlen(path) - 1);
		current_part = current_part->next_part;
	}

	if (chdir(path) == -1) {
		perror("cd");
		return false;
	}

	return true;
}

/**
 * Internal exit/quit command.
 */
static int shell_exit(void)
{
	return SHELL_EXIT;
}

/**
 * Parse a simple command (internal, environment variable assignment,
 * external command).
 */
static int parse_simple(simple_command_t *s, int level, command_t *father)
{
	if (!s || !s->verb || !s->verb->string)
		return -1;

	char *args[BUFFER] = {NULL};
	char buffer[BUFFER] = {0};
	int arg_count = 0;

	memcpy(buffer, s->verb->string, sizeof(buffer) - 1);
	args[arg_count++] = strdup(buffer);

	word_t *param = s->params;

	while (param != NULL) {
		memcpy(buffer, param->string, sizeof(buffer) - 1);
		args[arg_count++] = strdup(buffer);
		param = param->next_word;
	}

	args[arg_count] = NULL;

	if (strcmp(args[0], "cd") == 0) {
		int original_stdout = dup(STDOUT_FILENO);

		if (s->out != NULL) {
			int fd_out;

			if (!handle_output_redirection(s, &fd_out))
				return EXIT_FAILURE;

			close(fd_out);
		}

		bool result = shell_cd(s->params);

		// restore stdout
		if (s->out != NULL) {
			dup2(original_stdout, STDOUT_FILENO);
			close(original_stdout);
		}

		for (int i = 0; i < arg_count; i++)
			free(args[i]);

		if (!result)
			return EXIT_FAILURE;
		return EXIT_SUCCESS;

	} else if (strcmp(args[0], "exit") == 0 || strcmp(args[0], "quit") == 0) {
		for (int i = 0; i < arg_count; i++)
			free(args[i]);
		return shell_exit();
	}

	int pid = fork();

	if (pid == -1) {
		perror("fork");
		for (int i = 0; i < arg_count; i++)
			free(args[i]);
		return EXIT_FAILURE;
	}

	if (pid == 0) {
		// input redirection (`<`)
		if (s->in != NULL) {
			int fd_in = open(s->in->string, O_RDONLY);

			if (fd_in < 0) {
				perror("open input");
				exit(EXIT_FAILURE);
			}
			dup2(fd_in, STDIN_FILENO);
			close(fd_in);
		}

		if (s->out != NULL && s->err != NULL) {
			// combined stdout and stderr redirection (`&>)
			if (strcmp(s->out->string, s->err->string) == 0) {
				int flags = O_WRONLY | O_CREAT | (s->io_flags & IO_OUT_APPEND ? O_APPEND : O_TRUNC);
				int fd_out_err = open(s->out->string, flags, 0644);

				if (fd_out_err < 0) {
					perror("open output and error file");
					exit(EXIT_FAILURE);
				}
				// redirect stdout and stderr to the same file
				dup2(fd_out_err, STDOUT_FILENO);
				dup2(fd_out_err, STDERR_FILENO);
				close(fd_out_err);
			} else {
				// stdout redirection (`>`, `>>`)
				int fd_out;

				if (!handle_output_redirection(s, &fd_out))
					return EXIT_FAILURE;

				close(fd_out);

				// stderr redirection (`2>`, `2>>`)
				int fd_err;

				if (!handle_error_redirection(s, &fd_err))
					return EXIT_FAILURE;

				close(fd_err);
			}
		} else {
			// stdout redirection (`>`, `>>`)
			if (s->out != NULL) {
				int fd_out;

				if (!handle_output_redirection(s, &fd_out))
					return EXIT_FAILURE;

				close(fd_out);
			}

			// stderr redirection (`2>`, `2>>`)
			if (s->err != NULL) {
				int fd_err;

				if (!handle_error_redirection(s, &fd_err))
					return EXIT_FAILURE;

				close(fd_err);
			}
		}


		execvp(args[0], args);
		fprintf(stderr, "Execution failed for '%s'\n", args[0]);
		exit(EXIT_FAILURE);
	}

	// parent process
	int status;

	int wait_ret = waitpid(pid, &status, 0);

	DIE(wait_ret < 0, "waitpid");

	for (int i = 0; i < arg_count; i++)
		free(args[i]);

	if (WIFEXITED(status))
		return WEXITSTATUS(status);

	return EXIT_FAILURE;
}

/**
 * Process two commands in parallel, by creating two children.
 */
static bool run_in_parallel(command_t *cmd1, command_t *cmd2, int level, command_t *father)
{
	int pid1 = fork();

	if (pid1 == -1) {
		perror("fork first child in parallel");
		return false;
	}

	if (pid1 == 0)
		exit(parse_command(cmd1, level + 1, father));

	int pid2 = fork();

	if (pid2 == -1) {
		perror("fork second child in parallel");
		return false;
	}

	if (pid2 == 0)
		exit(parse_command(cmd2, level + 1, father));

	int status1, status2;

	int wait_ret = waitpid(pid1, &status1, 0);

	DIE(wait_ret < 0, "waitpid1 in parallel");

	wait_ret = waitpid(pid2, &status2, 0);
	DIE(wait_ret < 0, "waitpid2 in parallel");

	return (WIFEXITED(status1) && WEXITSTATUS(status1) == 0) &&
		   (WIFEXITED(status2) && WEXITSTATUS(status2) == 0);
}

/**
 * Run commands by creating an anonymous pipe (cmd1 | cmd2).
 */
static bool run_on_pipe(command_t *cmd1, command_t *cmd2, int level, command_t *father)
{
	 int pipefd[2];

	if (pipe(pipefd) == -1) {
		perror("pipe");
		return false;
	}

	int pid1 = fork();

	if (pid1 == -1) {
		perror("fork first child in pipe");
		return false;
	}

	if (pid1 == 0) { // cmd1
		close(pipefd[READ]);  // close unused read end
		int ret = dup2(pipefd[WRITE], STDOUT_FILENO);  // redirect stdout to pipe write end

		DIE(ret < 0, "dup2");
		close(pipefd[WRITE]); // close after dup

		exit(parse_command(cmd1, level + 1, father));
	}

	int pid2 = fork();

	if (pid2 == -1) {
		perror("fork second child in pipe");
		return false;
	}

	if (pid2 == 0) { // cmd2
		close(pipefd[WRITE]);  // close unused write end
		int ret = dup2(pipefd[READ], STDIN_FILENO);  // redirect stdin to pipe read end

		DIE(ret < 0, "dup2");
		close(pipefd[READ]); // close after dup

		exit(parse_command(cmd2, level + 1, father));
	}

	// parent process: close both ends of the pipe
	close(pipefd[READ]);
	close(pipefd[WRITE]);

	int status1, status2;

	int wait_ret = waitpid(pid1, &status1, 0);

	DIE(wait_ret < 0, "waitpid1 in pipe");

	wait_ret = waitpid(pid2, &status2, 0);

	DIE(wait_ret < 0, "waitpid2 in pipe");

	if (WIFEXITED(status2))
		return WEXITSTATUS(status2);

	return false;
}

/**
 * Parse and execute a command.
 */
int parse_command(command_t *c, int level, command_t *father)
{
	if (c == NULL)
		return -1;


	if (c->op == OP_NONE)
		return parse_simple(c->scmd, level, father);


	switch (c->op) {
	case OP_SEQUENTIAL:
		parse_command(c->cmd1, level + 1, c);
		return parse_command(c->cmd2, level + 1, c);

	case OP_PARALLEL:
		return run_in_parallel(c->cmd1, c->cmd2, level, c);

	case OP_CONDITIONAL_NZERO:
		if (parse_command(c->cmd1, level + 1, c) != 0)
			return parse_command(c->cmd2, level + 1, c);
		break;

	case OP_CONDITIONAL_ZERO:
		if (parse_command(c->cmd1, level + 1, c) == 0)
			return parse_command(c->cmd2, level + 1, c);
		break;

	case OP_PIPE:
		return run_on_pipe(c->cmd1, c->cmd2, level, c);

	default:
		return SHELL_EXIT;
	}

	return 0;
}
