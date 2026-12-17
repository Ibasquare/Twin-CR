/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#include "ProcessLauncher.h"

#include <spdlog/spdlog.h>

#include <stdexcept>
#include <unistd.h>

#if !defined(_WIN32)
#include <csignal>
#include <spawn.h>

/**
 * Equivalent of subprocess_create() with combined stdout and stderr, but in a new process group (not supported by subprocess.h), such
 * that kill() can kill the process and all its children, but not the orchestrator. As with subprocess_create(), the environment is empty.
 */
static int createInNewProcessGroup(const char* const command[], subprocess_s* process) {
    int in[2];
    int out[2];
    if (pipe(in) != 0) return -1;
    if (pipe(out) != 0) {
        close(in[0]);
        close(in[1]);
        return -1;
    }

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addclose(&actions, in[1]);
    posix_spawn_file_actions_adddup2(&actions, in[0], STDIN_FILENO);
    posix_spawn_file_actions_addclose(&actions, out[0]);
    posix_spawn_file_actions_adddup2(&actions, out[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, STDOUT_FILENO, STDERR_FILENO);

    posix_spawnattr_t attributes;
    posix_spawnattr_init(&attributes);
    posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&attributes, 0);  // 0: new group, whose id is the pid of the child

    char* const environment[] = {nullptr};
    pid_t child = 0;
    int rc = posix_spawn(&child, command[0], &actions, &attributes, const_cast<char* const*>(command), environment);
    posix_spawnattr_destroy(&attributes);
    posix_spawn_file_actions_destroy(&actions);

    close(in[0]);
    close(out[1]);
    if (rc != 0) {
        close(in[1]);
        close(out[0]);
        return -1;
    }
    *process = {};
    process->stdin_file = fdopen(in[1], "wb");
    process->stdout_file = fdopen(out[0], "rb");
    process->stderr_file = process->stdout_file;
    process->child = child;
    process->alive = 1;
    return 0;
}
#endif

ProcessLauncher::ProcessLauncher() {
    // Launch a bash that will read the actual command from stdin
    #if defined(_WIN32)
    const char* shell[] = {"powershell", "-Command", "-", NULL};
    int rc = subprocess_create(shell,
                                   subprocess_option_combined_stdout_stderr |
                                   subprocess_option_enable_async |
                                   subprocess_option_no_window,
                                   &subprocess_);
    #else
    const char* shell[] = {"/bin/sh", "-s", NULL};
    int rc = createInNewProcessGroup(shell, &subprocess_);
    #endif
    if (rc != 0) {
        #if defined(_WIN32)
        throw std::runtime_error("Could not start powershell");
        #else
        throw std::runtime_error("Could not start /bin/sh");
        #endif
    }
    cmd_running_ = false;
}

ProcessLauncher::~ProcessLauncher() {
    int exit_code = 0;
    subprocess_join(&subprocess_, &exit_code);

    // Close the stdout/stderr pipe fd directly instead of going through
    // fclose(). Under QEMU emulation with mimalloc, fclose() on the pipe
    // FILE* crashes in _IO_unsave_markers → mimalloc::free because the
    // internal libc FILE buffer was not allocated through mimalloc.
    if (subprocess_.stdout_file) {
        int fd = fileno(subprocess_.stdout_file);
        if (fd >= 0) close(fd);
        subprocess_.stdout_file = nullptr;
    }
    if (subprocess_.stderr_file && subprocess_.stderr_file != subprocess_.stdout_file) {
        int fd = fileno(subprocess_.stderr_file);
        if (fd >= 0) close(fd);
    }
    subprocess_.stderr_file = nullptr;

    subprocess_destroy(&subprocess_);
    spdlog::debug("ProcessLauncher: '{}' exited with code {}", cmd_, exit_code);
}

void ProcessLauncher::start(const std::string& cmd) {
    if (cmd_running_) {
        throw std::runtime_error("Process launcher in single use");
    }
    cmd_ = cmd;

    FILE* in = subprocess_stdin(&subprocess_);
    fputs((cmd_ + "\n").c_str(), in);
    fclose(in);
    subprocess_.stdin_file = SUBPROCESS_NULL;

    cmd_running_ = true;
}

void ProcessLauncher::kill() {
    #if defined(_WIN32)
    subprocess_terminate(&subprocess_);
    #else
    killpg(subprocess_.child, SIGKILL);  // The shell, Dynawo and its scripts: they have their own process group
    #endif
}

int ProcessLauncher::read_output(char *const buffer, unsigned int size) {
    return subprocess_read_stdout(&subprocess_, buffer, size);
}
