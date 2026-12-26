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
#elif defined(__linux__)
#include <sched.h>
#include <stdlib.h>
#endif

extern char** environ;

#if defined(__linux__)
typedef struct {
    bool      initialized;
    bool      heterogeneous;
    cpu_set_t perf_mask;
    cpu_set_t eff_mask;
    uint32_t  perf_cnt;
    uint32_t  eff_cnt;
} LinuxCoreGroups;

static LinuxCoreGroups s_linux_core_groups = {0};

static void linux_detect_core_groups(void) {
    if (s_linux_core_groups.initialized) return;
    s_linux_core_groups.initialized = true;
    CPU_ZERO(&s_linux_core_groups.perf_mask);
    CPU_ZERO(&s_linux_core_groups.eff_mask);

    enum { MAX_PROBE_CPUS = 256 };
    long max_scan = (CPU_SETSIZE < MAX_PROBE_CPUS) ? CPU_SETSIZE : MAX_PROBE_CPUS;

    /* Pass 1: cpufreq cpuinfo_max_freq tiers */
    unsigned long freqs[MAX_PROBE_CPUS];
    bool has_freq[MAX_PROBE_CPUS];
    memset(freqs, 0, sizeof(freqs));
    memset(has_freq, 0, sizeof(has_freq));

    unsigned long min_freq = 0, max_freq = 0;
    size_t seen_freq = 0;
    for (long cpu = 0; cpu < max_scan; ++cpu) {
        char path[128];
        (void)snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%ld/cpufreq/cpuinfo_max_freq", cpu);
        FILE* fp = fopen(path, "r");
        if (!fp) continue;
        unsigned long f = 0;
        if (fscanf(fp, "%lu", &f) == 1 && f > 0) {
            freqs[cpu] = f;
            has_freq[cpu] = true;
            if (seen_freq == 0 || f < min_freq) min_freq = f;
            if (seen_freq == 0 || f > max_freq) max_freq = f;
            seen_freq++;
        }
        fclose(fp);
    }

    if (seen_freq >= 2 && max_freq > min_freq) {
        for (long cpu = 0; cpu < max_scan; ++cpu) {
            if (!has_freq[cpu]) continue;
            if (freqs[cpu] == max_freq) {
                CPU_SET((int)cpu, &s_linux_core_groups.perf_mask);
                s_linux_core_groups.perf_cnt++;
            } else {
                CPU_SET((int)cpu, &s_linux_core_groups.eff_mask);
                s_linux_core_groups.eff_cnt++;
            }
        }
        if (s_linux_core_groups.perf_cnt > 0 && s_linux_core_groups.eff_cnt > 0) {
            s_linux_core_groups.heterogeneous = true;
            return;
        }
        CPU_ZERO(&s_linux_core_groups.perf_mask);
        CPU_ZERO(&s_linux_core_groups.eff_mask);
        s_linux_core_groups.perf_cnt = 0;
        s_linux_core_groups.eff_cnt  = 0;
    }

    /* Pass 2: fallback to /proc/cpuinfo CPU part hex values (e.g. A72 0xd08 > A53 0xd03) */
    FILE* ci = fopen("/proc/cpuinfo", "r");
    if (!ci) return;

    unsigned long parts[MAX_PROBE_CPUS];
    bool has_part[MAX_PROBE_CPUS];
    memset(parts, 0, sizeof(parts));
    memset(has_part, 0, sizeof(has_part));

    long cur_cpu = -1;
    unsigned long min_part = 0, max_part = 0;
    size_t seen_part = 0;
    char line[256];
    while (fgets(line, sizeof(line), ci) != nullptr) {
        long p = -1;
        unsigned long part = 0;
        if (sscanf(line, "processor : %ld", &p) == 1 || sscanf(line, "processor\t: %ld", &p) == 1) {
            cur_cpu = (p >= 0 && p < max_scan) ? p : -1;
        } else if (cur_cpu >= 0 &&
                   (sscanf(line, "CPU part : 0x%lx", &part) == 1 ||
                    sscanf(line, "CPU part\t: 0x%lx", &part) == 1)) {
            parts[cur_cpu] = part;
            has_part[cur_cpu] = true;
            if (seen_part == 0 || part < min_part) min_part = part;
            if (seen_part == 0 || part > max_part) max_part = part;
            seen_part++;
        }
    }
    fclose(ci);

    if (seen_part >= 2 && max_part > min_part) {
        for (long cpu = 0; cpu < max_scan; ++cpu) {
            if (!has_part[cpu]) continue;
            if (parts[cpu] == max_part) {
                CPU_SET((int)cpu, &s_linux_core_groups.perf_mask);
                s_linux_core_groups.perf_cnt++;
            } else {
                CPU_SET((int)cpu, &s_linux_core_groups.eff_mask);
                s_linux_core_groups.eff_cnt++;
            }
        }
        if (s_linux_core_groups.perf_cnt > 0 && s_linux_core_groups.eff_cnt > 0) {
            s_linux_core_groups.heterogeneous = true;
        }
    }
}
#endif

bool gnp_host_core_groups(uint32_t* out_perf_cnt, uint32_t* out_eff_cnt) {
#if defined(__linux__)
    linux_detect_core_groups();
    if (out_perf_cnt) *out_perf_cnt = s_linux_core_groups.perf_cnt;
    if (out_eff_cnt)  *out_eff_cnt  = s_linux_core_groups.eff_cnt;
    return s_linux_core_groups.heterogeneous;
#else
    RCRE_CpuTopology topo = rcre_cpu_get_topology();
    if (out_perf_cnt) *out_perf_cnt = topo.perf_cores;
    if (out_eff_cnt)  *out_eff_cnt  = topo.eff_cores;
    return (topo.perf_cores > 0 && topo.eff_cores > 0);
#endif
}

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

#if defined(__linux__)
    if (spec->core_policy == GNP_CORES_PERF || spec->core_policy == GNP_CORES_EFF) {
        linux_detect_core_groups();
        if (s_linux_core_groups.heterogeneous) {
            const cpu_set_t* mask = (spec->core_policy == GNP_CORES_PERF)
                                    ? &s_linux_core_groups.perf_mask
                                    : &s_linux_core_groups.eff_mask;
            /* Fail soft if child already exited */
            (void)sched_setaffinity(pid, sizeof(cpu_set_t), mask);
        }
    }
#endif

    *out_pid = pid;
    return 0;
}
