/**
 * @file spawn.c
 * @brief Direct Shell-Bypass posix_spawnp Engine with Apple Silicon QoS & CUDA Env Injection
 */

#include "gnewp.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <pthread/qos.h>
#include <pthread/spawn.h>
#endif

extern char** environ;

static char** spawn_build_envp(int32_t cuda_dev_id, RCRE_Arena* scratch) {
    if (cuda_dev_id < 0) {
        return environ;
    }

    size_t count = 0;
    if (environ) {
        while (environ[count] != nullptr) {
            count++;
        }
    }

    char** env_copy = (char**)rcre_arena_alloc(scratch, (count + 2) * sizeof(char*), 8);
    if (!env_copy) {
        return environ;
    }

    RCRE_StrBuilder kv = rcre_sb_init(scratch, 40);
    (void)rcre_sb_append_cstr(&kv, "CUDA_VISIBLE_DEVICES=");
    (void)rcre_sb_append_i64(&kv, (int64_t)cuda_dev_id);
    char* cuda_entry = rcre_sb_to_cstr(&kv);
    if (!cuda_entry) {
        return environ;
    }

    size_t out_idx = 0;
    bool replaced = false;
    for (size_t i = 0; i < count; ++i) {
        if (strncmp(environ[i], "CUDA_VISIBLE_DEVICES=", 21) == 0) {
            if (!replaced) {
                env_copy[out_idx++] = cuda_entry;
                replaced = true;
            }
        } else {
            env_copy[out_idx++] = environ[i];
        }
    }
    if (!replaced) {
        env_copy[out_idx++] = cuda_entry;
    }
    env_copy[out_idx] = nullptr;
    return env_copy;
}

int gnp_spawn_process(const GNP_SpawnSpec* spec,
                      RCRE_Arena* scratch,
                      pid_t* out_pid) {
    if (!spec || !scratch || !out_pid) return -1;
    *out_pid = -1;

    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0) {
        return -1;
    }

    posix_spawnattr_t attr;
    if (posix_spawnattr_init(&attr) != 0) {
        posix_spawn_file_actions_destroy(&actions);
        return -1;
    }

    /* Reset default signal dispositions, unblock signals, and isolate each job
     * in its own process group (pgid = child pid) so SIGTERM / --halt now,fail=1
     * terminates shell wrappers together with all grandchild processes. */
    short flags = POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETPGROUP;
    sigset_t empty_mask;
    sigemptyset(&empty_mask);
    sigset_t def_sigs;
    sigemptyset(&def_sigs);
    sigaddset(&def_sigs, SIGINT);
    sigaddset(&def_sigs, SIGTERM);
    sigaddset(&def_sigs, SIGPIPE);
    sigaddset(&def_sigs, SIGCHLD);

    (void)posix_spawnattr_setsigmask(&attr, &empty_mask);
    (void)posix_spawnattr_setsigdefault(&attr, &def_sigs);
    (void)posix_spawnattr_setpgroup(&attr, 0);
    (void)posix_spawnattr_setflags(&attr, flags);

#if defined(__APPLE__)
    /* Apple Silicon E-core steering via Mach QoS spawn attribute */
    if (spec->core_policy == GNP_CORES_EFF) {
        (void)posix_spawnattr_set_qos_class_np(&attr, QOS_CLASS_UTILITY);
    }
#else
    (void)spec->core_policy;
#endif

    int rc = 0;
    if (spec->stdin_fd >= 0) {
        rc = posix_spawn_file_actions_adddup2(&actions, spec->stdin_fd, STDIN_FILENO);
    } else {
        /* Redirect non-pipe jobs' stdin to /dev/null so children never steal terminal input */
        rc = posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    }
    if (rc == 0 && spec->stdout_fd >= 0) {
        rc = posix_spawn_file_actions_adddup2(&actions, spec->stdout_fd, STDOUT_FILENO);
    }
    if (rc == 0 && spec->stderr_fd >= 0) {
        rc = posix_spawn_file_actions_adddup2(&actions, spec->stderr_fd, STDERR_FILENO);
    }

    if (rc != 0) {
        posix_spawnattr_destroy(&attr);
        posix_spawn_file_actions_destroy(&actions);
        return -1;
    }

    char** child_env = spawn_build_envp(spec->cuda_dev_id, scratch);
    char* sh_argv[4];
    char* const* exec_argv = spec->argv;
    const char* file = nullptr;

    if (exec_argv != nullptr && exec_argv[0] != nullptr) {
        file = exec_argv[0];
    } else if (spec->shell_cmd != nullptr) {
        sh_argv[0] = (char*)(uintptr_t)"/bin/sh";
        sh_argv[1] = (char*)(uintptr_t)"-c";
        sh_argv[2] = (char*)(uintptr_t)spec->shell_cmd;
        sh_argv[3] = nullptr;
        file = "/bin/sh";
        exec_argv = sh_argv;
    } else {
        posix_spawnattr_destroy(&attr);
        posix_spawn_file_actions_destroy(&actions);
        return -1;
    }

    pid_t pid = -1;
    int spawn_err = posix_spawnp(&pid, file, &actions, &attr, exec_argv, child_env);

    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);

    if (spawn_err != 0) {
        errno = spawn_err;
        return -1;
    }

    *out_pid = pid;
    return 0;
}
