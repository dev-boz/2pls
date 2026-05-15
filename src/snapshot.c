#include "2pls/snapshot.h"
#include "2pls/log.h"
#include "2pls/procfs.h"
#include "2pls/store.h"
#include "2pls/util.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <linux/prctl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/ptrace.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

struct frozen_process {
    struct twopls_thread_list threads;
};

static bool thread_list_contains(const struct twopls_thread_list *threads, pid_t tid) {
    for (size_t i = 0; i < threads->count; ++i) {
        if (threads->items[i] == tid) {
            return true;
        }
    }
    return false;
}

static int thread_list_append(struct twopls_thread_list *threads, pid_t tid) {
    pid_t *items = realloc(threads->items, sizeof(*items) * (threads->count + 1u));
    if (items == NULL) {
        return -1;
    }
    threads->items = items;
    threads->items[threads->count++] = tid;
    return 0;
}

static int freeze_process(pid_t pid, struct frozen_process *frozen) {
    size_t seized_count = 0;
    unsigned retry = 0;

    memset(frozen, 0, sizeof(*frozen));

    if (twopls_procfs_list_threads(pid, &frozen->threads) != 0) {
        return -1;
    }

    for (;;) {
        size_t start = seized_count;
        struct twopls_thread_list observed = {0};

        for (size_t i = start; i < frozen->threads.count; ++i) {
            if (ptrace(PTRACE_SEIZE, frozen->threads.items[i], NULL, NULL) != 0) {
                goto fail;
            }
            seized_count = i + 1u;
        }

        for (size_t i = start; i < frozen->threads.count; ++i) {
            if (ptrace(PTRACE_INTERRUPT, frozen->threads.items[i], NULL, NULL) != 0) {
                goto fail;
            }
        }

        for (size_t i = start; i < frozen->threads.count; ++i) {
            int status = 0;
            if (waitpid(frozen->threads.items[i], &status, __WALL) < 0) {
                goto fail;
            }
            if (!WIFSTOPPED(status) || WSTOPSIG(status) != SIGTRAP) {
                errno = EBUSY;
                goto fail;
            }
        }

        if (twopls_procfs_list_threads(pid, &observed) != 0) {
            goto fail;
        }

        for (size_t i = 0; i < observed.count; ++i) {
            if (!thread_list_contains(&frozen->threads, observed.items[i]) &&
                thread_list_append(&frozen->threads, observed.items[i]) != 0) {
                twopls_thread_list_free(&observed);
                goto fail;
            }
        }

        if (observed.count == frozen->threads.count) {
            twopls_thread_list_free(&observed);
            return 0;
        }

        twopls_thread_list_free(&observed);
        retry += 1u;
        if (retry >= 4u) {
            errno = EBUSY;
            goto fail;
        }
    }

fail:
    for (size_t i = 0; i < seized_count; ++i) {
        ptrace(PTRACE_DETACH, frozen->threads.items[i], NULL, NULL);
    }
    twopls_thread_list_free(&frozen->threads);
    return -1;
}

static void thaw_process(struct frozen_process *frozen) {
    size_t i;
    for (i = 0; i < frozen->threads.count; ++i) {
        ptrace(PTRACE_DETACH, frozen->threads.items[i], NULL, NULL);
    }
    twopls_thread_list_free(&frozen->threads);
}

static int store_proc_entry(struct twopls_store_writer *store, pid_t pid, const char *proc_name, const char *entry_name) {
    char *data = NULL;
    size_t size = 0;
    int rc = -1;

    if (twopls_read_proc_file(pid, proc_name, &data, &size) != 0) {
        return -1;
    }
    rc = twopls_store_write_entry(store, entry_name, data, size);
    free(data);
    return rc;
}

static int capture_thread_pointer_via_prctl(pid_t tid, int mem_fd, uint64_t *value_out) {
    struct user_regs_struct saved_regs;
    struct user_regs_struct regs;
    unsigned char original[3];
    unsigned char scratch_bytes[sizeof(uint64_t)];
    const unsigned char trampoline[3] = {0x0f, 0x05, 0xcc};
    uint64_t scratch_addr;
    int status = 0;

    if (value_out == NULL) {
        errno = EINVAL;
        return -1;
    }
    *value_out = 0;

    if (ptrace(PTRACE_GETREGS, tid, NULL, &saved_regs) != 0) {
        return -1;
    }
    if (saved_regs.rsp < 0x40u) {
        errno = ERANGE;
        return -1;
    }
    scratch_addr = saved_regs.rsp - sizeof(uint64_t);

    if (pread(mem_fd, original, sizeof(original), (off_t) saved_regs.rip) != (ssize_t) sizeof(original) ||
        pread(mem_fd, scratch_bytes, sizeof(scratch_bytes), (off_t) scratch_addr) != (ssize_t) sizeof(scratch_bytes) ||
        pwrite(mem_fd, trampoline, sizeof(trampoline), (off_t) saved_regs.rip) != (ssize_t) sizeof(trampoline)) {
        return -1;
    }

    regs = saved_regs;
    regs.rax = SYS_prctl;
    regs.rdi = PR_GET_TID_ADDRESS;
    regs.rsi = scratch_addr;
    regs.rdx = 0;
    regs.r10 = 0;
    regs.r8 = 0;
    regs.r9 = 0;

    if (ptrace(PTRACE_SETREGS, tid, NULL, &regs) != 0 ||
        ptrace(PTRACE_CONT, tid, NULL, NULL) != 0 ||
        waitpid(tid, &status, __WALL) < 0 ||
        !WIFSTOPPED(status) ||
        WSTOPSIG(status) != SIGTRAP ||
        pread(mem_fd, value_out, sizeof(*value_out), (off_t) scratch_addr) != (ssize_t) sizeof(*value_out) ||
        pwrite(mem_fd, scratch_bytes, sizeof(scratch_bytes), (off_t) scratch_addr) != (ssize_t) sizeof(scratch_bytes) ||
        pwrite(mem_fd, original, sizeof(original), (off_t) saved_regs.rip) != (ssize_t) sizeof(original) ||
        ptrace(PTRACE_SETREGS, tid, NULL, &saved_regs) != 0) {
        int saved_errno = errno;
        if (pwrite(mem_fd, scratch_bytes, sizeof(scratch_bytes), (off_t) scratch_addr) < 0) {
            saved_errno = saved_errno == 0 ? errno : saved_errno;
        }
        if (pwrite(mem_fd, original, sizeof(original), (off_t) saved_regs.rip) < 0) {
            saved_errno = saved_errno == 0 ? errno : saved_errno;
        }
        (void) ptrace(PTRACE_SETREGS, tid, NULL, &saved_regs);
        errno = saved_errno;
        return -1;
    }

    return 0;
}

static int store_thread_status(struct twopls_store_writer *store, pid_t pid, pid_t tid) {
    char proc_path[TWOPLS_MAX_PATH];
    char entry_path[64];
    char *data = NULL;
    size_t size = 0;
    int rc;

    snprintf(proc_path, sizeof(proc_path), "/proc/%ld/task/%ld/status", (long) pid, (long) tid);
    if (twopls_read_file(proc_path, &data, &size) != 0) {
        return -1;
    }

    snprintf(entry_path, sizeof(entry_path), "threads/%ld.status.txt", (long) tid);
    rc = twopls_store_write_entry(store, entry_path, data, size);
    free(data);
    return rc;
}

static int store_thread_registers(struct twopls_store_writer *store,
                                  pid_t pid,
                                  int mem_fd,
                                  const struct twopls_thread_list *threads) {
    size_t i;
    if (mem_fd < 0) {
        errno = EINVAL;
        return -1;
    }

    for (i = 0; i < threads->count; ++i) {
        struct user_regs_struct regs;
        struct user_fpregs_struct fpregs;
        char path[64];
        FILE *stream;
        char *data = NULL;
        size_t size = 0;

        if (ptrace(PTRACE_GETREGS, threads->items[i], NULL, &regs) != 0) {
            return -1;
        }

        if (ptrace(PTRACE_GETFPREGS, threads->items[i], NULL, &fpregs) != 0) {
            return -1;
        }

        stream = open_memstream(&data, &size);
        if (stream == NULL) {
            free(data);
            return -1;
        }

        fprintf(stream,
                "rip=0x%llx\nrsp=0x%llx\nrbp=0x%llx\nrax=0x%llx\nrbx=0x%llx\nrcx=0x%llx\n"
                "rdx=0x%llx\nrsi=0x%llx\nrdi=0x%llx\nr8=0x%llx\nr9=0x%llx\nr10=0x%llx\n"
                "r11=0x%llx\nr12=0x%llx\nr13=0x%llx\nr14=0x%llx\nr15=0x%llx\n"
                "eflags=0x%llx\ncs=0x%llx\nss=0x%llx\nfs_base=0x%llx\ngs_base=0x%llx\n",
                (unsigned long long) regs.rip,
                (unsigned long long) regs.rsp,
                (unsigned long long) regs.rbp,
                (unsigned long long) regs.rax,
                (unsigned long long) regs.rbx,
                (unsigned long long) regs.rcx,
                (unsigned long long) regs.rdx,
                (unsigned long long) regs.rsi,
                (unsigned long long) regs.rdi,
                (unsigned long long) regs.r8,
                (unsigned long long) regs.r9,
                (unsigned long long) regs.r10,
                (unsigned long long) regs.r11,
                (unsigned long long) regs.r12,
                (unsigned long long) regs.r13,
                (unsigned long long) regs.r14,
                (unsigned long long) regs.r15,
                (unsigned long long) regs.eflags,
                (unsigned long long) regs.cs,
                (unsigned long long) regs.ss,
                (unsigned long long) regs.fs_base,
                (unsigned long long) regs.gs_base);

        if (fclose(stream) != 0) {
            free(data);
            return -1;
        }

        snprintf(path, sizeof(path), "threads/%ld.regs", (long) threads->items[i]);
        if (twopls_store_write_entry(store, path, data, size) != 0) {
            free(data);
            return -1;
        }
        free(data);

        snprintf(path, sizeof(path), "threads/%ld.regs.bin", (long) threads->items[i]);
        if (twopls_store_write_entry(store, path, &regs, sizeof(regs)) != 0) {
            return -1;
        }

        snprintf(path, sizeof(path), "threads/%ld.fpregs.bin", (long) threads->items[i]);
        if (twopls_store_write_entry(store, path, &fpregs, sizeof(fpregs)) != 0) {
            close(mem_fd);
            return -1;
        }

        {
            char meta_path[64];
            char *meta_data = NULL;
            size_t meta_size = 0;
            FILE *meta = NULL;
            struct robust_list_head *robust_head = NULL;
            size_t robust_len = 0;
            uint64_t clear_tid = 0;

            if (store_thread_status(store, pid, threads->items[i]) != 0) {
                return -1;
            }

            if (syscall(SYS_get_robust_list, threads->items[i], &robust_head, &robust_len) != 0) {
                robust_head = NULL;
                robust_len = 0;
            }
            if (capture_thread_pointer_via_prctl(threads->items[i], mem_fd, &clear_tid) != 0) {
                clear_tid = 0;
            }

            meta = open_memstream(&meta_data, &meta_size);
            if (meta == NULL) {
                free(meta_data);
                return -1;
            }
            fprintf(meta,
                    "clear_tid=0x%llx\nrobust_head=0x%llx\nrobust_len=%zu\n",
                    (unsigned long long) clear_tid,
                    (unsigned long long) (uintptr_t) robust_head,
                    robust_len);
            if (fclose(meta) != 0) {
                free(meta_data);
                return -1;
            }

            snprintf(meta_path, sizeof(meta_path), "threads/%ld.meta.txt", (long) threads->items[i]);
            if (twopls_store_write_entry(store, meta_path, meta_data, meta_size) != 0) {
                free(meta_data);
                return -1;
            }
            free(meta_data);
        }
    }

    return 0;
}

static bool fd_needs_payload(const struct twopls_fd_entry *fd) {
    return fd->kind == TWOPLS_FD_MEMFD || strstr(fd->target, "(deleted)") != NULL;
}

static int store_fd_payload(struct twopls_store_writer *store, pid_t pid, const struct twopls_fd_entry *fd) {
    char proc_path[TWOPLS_MAX_PATH];
    char entry_path[64];
    char buffer[16384];
    struct stat st = {0};
    int payload_fd = -1;
    off_t offset = 0;

    snprintf(proc_path, sizeof(proc_path), "/proc/%ld/fd/%d", (long) pid, fd->fd);
    payload_fd = open(proc_path, O_RDONLY | O_CLOEXEC);
    if (payload_fd < 0) {
        return -1;
    }
    if (fstat(payload_fd, &st) != 0) {
        close(payload_fd);
        return -1;
    }

    snprintf(entry_path, sizeof(entry_path), "fdpayload/%d.bin", fd->fd);
    if (twopls_store_begin_entry(store, entry_path, (uint64_t) st.st_size) != 0) {
        close(payload_fd);
        return -1;
    }

    while (offset < st.st_size) {
        off_t remaining = st.st_size - offset;
        size_t chunk = remaining > (off_t) sizeof(buffer) ? sizeof(buffer) : (size_t) remaining;
        ssize_t nread = pread(payload_fd, buffer, chunk, offset);
        if (nread < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(payload_fd);
            return -1;
        }
        if (nread == 0) {
            break;
        }
        if (twopls_store_append_entry(store, buffer, (size_t) nread) != 0) {
            close(payload_fd);
            return -1;
        }
        offset += nread;
    }

    close(payload_fd);
    return 0;
}

static int store_fd_metadata(struct twopls_store_writer *store, pid_t pid, const struct twopls_fd_list *fds) {
    size_t i;
    char *manifest_data = NULL;
    size_t manifest_size = 0;
    FILE *manifest = open_memstream(&manifest_data, &manifest_size);

    if (manifest == NULL) {
        return -1;
    }

    for (i = 0; i < fds->count; ++i) {
        char proc_path[TWOPLS_MAX_PATH];
        char entry_path[64];
        char *data = NULL;
        size_t size = 0;

        fprintf(manifest, "%d\t%s\t%s\n", fds->items[i].fd, twopls_fd_kind_name(fds->items[i].kind), fds->items[i].target);
        snprintf(proc_path, sizeof(proc_path), "/proc/%ld/fdinfo/%d", (long) pid, fds->items[i].fd);
        snprintf(entry_path, sizeof(entry_path), "fdinfo/%d.txt", fds->items[i].fd);

        if (twopls_read_file(proc_path, &data, &size) == 0) {
            if (twopls_store_write_entry(store, entry_path, data, size) != 0) {
                fclose(manifest);
                free(manifest_data);
                free(data);
                return -1;
            }
            free(data);
        }

        if (fd_needs_payload(&fds->items[i]) && store_fd_payload(store, pid, &fds->items[i]) != 0) {
            fclose(manifest);
            free(manifest_data);
            return -1;
        }

        if (fds->items[i].kind == TWOPLS_FD_TTY) {
            char tty_entry[64];
            char *tty_data = NULL;
            size_t tty_size = 0;
            FILE *tty_stream;
            struct termios term;
            struct winsize win;
            int fd;

            snprintf(proc_path, sizeof(proc_path), "/proc/%ld/fd/%d", (long) pid, fds->items[i].fd);
            fd = open(proc_path, O_RDONLY | O_CLOEXEC);
            if (fd < 0) {
                continue;
            }

            tty_stream = open_memstream(&tty_data, &tty_size);
            if (tty_stream == NULL) {
                close(fd);
                fclose(manifest);
                free(manifest_data);
                return -1;
            }

            if (tcgetattr(fd, &term) == 0) {
                fprintf(tty_stream, "iflag=%u\noflag=%u\ncflag=%u\nlflag=%u\n", term.c_iflag, term.c_oflag, term.c_cflag, term.c_lflag);
            }
            if (ioctl(fd, TIOCGWINSZ, &win) == 0) {
                fprintf(tty_stream, "rows=%u\ncols=%u\nxpixels=%u\nypixels=%u\n", win.ws_row, win.ws_col, win.ws_xpixel, win.ws_ypixel);
            }
            close(fd);
            if (fclose(tty_stream) != 0) {
                free(tty_data);
                fclose(manifest);
                free(manifest_data);
                return -1;
            }

            snprintf(tty_entry, sizeof(tty_entry), "pty/%d.txt", fds->items[i].fd);
            if (twopls_store_write_entry(store, tty_entry, tty_data, tty_size) != 0) {
                free(tty_data);
                fclose(manifest);
                free(manifest_data);
                return -1;
            }
            free(tty_data);
        }
    }

    if (fclose(manifest) != 0) {
        free(manifest_data);
        return -1;
    }

    if (twopls_store_write_entry(store, "fds.tsv", manifest_data, manifest_size) != 0) {
        free(manifest_data);
        return -1;
    }
    free(manifest_data);
    return 0;
}

static int store_regions(struct twopls_store_writer *store,
                         pid_t pid,
                         int mem_fd,
                         const struct twopls_map_list *maps,
                         uint64_t *bytes_written_out,
                         size_t *count_out,
                         char **summary_data_out,
                         size_t *summary_size_out) {
    size_t i;
    char *summary_data = NULL;
    size_t summary_size = 0;
    FILE *summary = open_memstream(&summary_data, &summary_size);
    uint64_t total_bytes = 0;
    size_t captured_regions = 0;

    if (summary == NULL) {
        return -1;
    }

    for (i = 0; i < maps->count; ++i) {
        const struct twopls_map_region *region = &maps->items[i];
        uint64_t region_size = region->end > region->start ? region->end - region->start : 0;
        char entry_path[64];

        if (region_size == 0) {
            continue;
        }

        fprintf(summary, "%zu\t0x%llx\t0x%llx\t%s\t0x%llx\t%s\t%lu\t%s\n",
                i,
                (unsigned long long) region->start,
                (unsigned long long) region->end,
                region->perms,
                (unsigned long long) region->offset,
                region->dev,
                region->inode,
                region->path[0] != '\0' ? region->path : "-");

        if (strchr(region->perms, 'r') == NULL ||
            strstr(region->path, "[vsyscall]") != NULL ||
            strstr(region->path, "[vvar]") != NULL) {
            continue;
        }

        snprintf(entry_path, sizeof(entry_path), "regions/%04zu.bin", i);
        if (twopls_store_begin_entry(store, entry_path, region_size) != 0) {
            fclose(summary);
            free(summary_data);
            return -1;
        }

        for (uint64_t offset = 0; offset < region_size;) {
            struct iovec local_iov;
            struct iovec remote_iov;
            char buffer[65536];
            size_t chunk = (size_t) ((region_size - offset) > sizeof(buffer) ? sizeof(buffer) : (region_size - offset));
            ssize_t rc;

            local_iov.iov_base = buffer;
            local_iov.iov_len = chunk;
            remote_iov.iov_base = (void *) (uintptr_t) (region->start + offset);
            remote_iov.iov_len = chunk;

            rc = process_vm_readv(pid, &local_iov, 1, &remote_iov, 1, 0);
            if (rc < 0 || (size_t) rc != chunk) {
                size_t copied = rc > 0 ? (size_t) rc : 0u;
                ssize_t mem_rc = -1;
                size_t filled = copied;

                if (copied > chunk) {
                    copied = 0;
                }

                if (mem_fd >= 0 && copied < chunk) {
                    mem_rc = pread(mem_fd, buffer + copied, chunk - copied, (off_t) (region->start + offset + copied));
                }

                if (mem_rc > 0) {
                    filled += (size_t) mem_rc;
                }

                if (filled < chunk) {
                    twopls_log(TWOPLS_LOG_WARN, "using zero-fill for unreadable region bytes 0x%llx-0x%llx: %s",
                               (unsigned long long) (region->start + offset + filled),
                               (unsigned long long) (region->start + offset + chunk),
                               mem_rc < 0 ? strerror(errno) : "short read");
                    memset(buffer + filled, 0, chunk - filled);
                    rc = (ssize_t) chunk;
                } else {
                    rc = (ssize_t) chunk;
                }
            }

            if (twopls_store_append_entry(store, buffer, (size_t) rc) != 0) {
                fclose(summary);
                free(summary_data);
                return -1;
            }
            offset += (uint64_t) rc;
            total_bytes += (uint64_t) rc;
        }

        captured_regions += 1;
    }

    if (fclose(summary) != 0) {
        free(summary_data);
        return -1;
    }

    *bytes_written_out = total_bytes;
    *count_out = captured_regions;
    *summary_data_out = summary_data;
    *summary_size_out = summary_size;
    return 0;
}

int twopls_snapshot_capture(const struct twopls_snapshot_options *options, struct twopls_snapshot_result *result) {
    struct frozen_process frozen = {0};
    struct twopls_map_list maps = {0};
    struct twopls_fd_list fds = {0};
    struct twopls_store_writer store = {0};
    char archive_path[TWOPLS_MAX_PATH];
    char snapshot_id[64];
    char *regions_tsv = NULL;
    size_t regions_tsv_size = 0;
    char *manifest_data = NULL;
    size_t manifest_size = 0;
    FILE *manifest = NULL;
    size_t child_count = 0;
    char cwd[TWOPLS_MAX_PATH] = "";
    char exe[TWOPLS_MAX_PATH] = "";
    uint64_t region_bytes = 0;
    size_t region_count = 0;
    int mem_fd = -1;
    int rc = -1;

    if (options == NULL || result == NULL || options->checkpoint_dir == NULL) {
        errno = EINVAL;
        return -1;
    }

    if (twopls_procfs_count_children(options->pid, &child_count) != 0) {
        return -1;
    }

    snprintf(snapshot_id, sizeof(snapshot_id), "%llu", (unsigned long long) twopls_now_millis());
    snprintf(archive_path, sizeof(archive_path), "%s/snapshot-%s.2pls", options->checkpoint_dir, snapshot_id);

    if (twopls_ensure_dir(options->checkpoint_dir) != 0) {
        return -1;
    }

    if (freeze_process(options->pid, &frozen) != 0) {
        return -1;
    }

    if (twopls_store_open_writer(&store, archive_path) != 0 ||
        twopls_procfs_read_maps(options->pid, &maps) != 0 ||
        twopls_procfs_read_fds(options->pid, &fds) != 0) {
        goto cleanup;
    }

    {
        char mem_path[TWOPLS_MAX_PATH];
        snprintf(mem_path, sizeof(mem_path), "/proc/%ld/mem", (long) options->pid);
        mem_fd = open(mem_path, O_RDWR);
    }

    twopls_pid_link(options->pid, "cwd", cwd, sizeof(cwd));
    twopls_pid_link(options->pid, "exe", exe, sizeof(exe));

    manifest = open_memstream(&manifest_data, &manifest_size);
    if (manifest == NULL) {
        goto cleanup;
    }

    fprintf(manifest,
            "snapshot_id=%s\npid=%ld\nthreads=%zu\nchildren=%zu\ncwd=%s\nexe=%s\nmaps=%zu\nfds=%zu\n",
            snapshot_id,
            (long) options->pid,
            frozen.threads.count,
            child_count,
            cwd,
            exe,
            maps.count,
            fds.count);

    if (fclose(manifest) != 0) {
        manifest = NULL;
        goto cleanup;
    }
    manifest = NULL;

    if (twopls_store_write_entry(&store, "manifest.txt", manifest_data, manifest_size) != 0 ||
        store_proc_entry(&store, options->pid, "maps", "raw/maps.txt") != 0 ||
        store_proc_entry(&store, options->pid, "status", "raw/status.txt") != 0 ||
        store_proc_entry(&store, options->pid, "cmdline", "raw/cmdline.bin") != 0 ||
        store_proc_entry(&store, options->pid, "environ", "raw/environ.bin") != 0 ||
        store_thread_registers(&store, options->pid, mem_fd, &frozen.threads) != 0 ||
        store_fd_metadata(&store, options->pid, &fds) != 0 ||
        store_regions(&store, options->pid, mem_fd, &maps, &region_bytes, &region_count, &regions_tsv, &regions_tsv_size) != 0 ||
        twopls_store_write_entry(&store, "regions.tsv", regions_tsv, regions_tsv_size) != 0) {
        goto cleanup;
    }

    if (options->relay_map_path != NULL && options->relay_map_path[0] != '\0') {
        char *relay_data = NULL;
        size_t relay_size = 0;
        if (twopls_read_file(options->relay_map_path, &relay_data, &relay_size) == 0) {
            if (twopls_store_write_entry(&store, "relay.map", relay_data, relay_size) != 0) {
                free(relay_data);
                goto cleanup;
            }
            free(relay_data);
        }
    }

    if (twopls_store_close_writer(&store) != 0) {
        goto cleanup;
    }

    if (options->clear_soft_dirty) {
        int fd = -1;
        char clear_refs_path[TWOPLS_MAX_PATH];
        snprintf(clear_refs_path, sizeof(clear_refs_path), "/proc/%ld/clear_refs", (long) options->pid);
        fd = open(clear_refs_path, O_WRONLY);
        if (fd >= 0) {
            if (write(fd, "4", 1) < 0) {
                twopls_log(TWOPLS_LOG_WARN, "failed to clear soft-dirty bits for pid %ld: %s",
                           (long) options->pid, strerror(errno));
            }
            close(fd);
        }
    }

    memset(result, 0, sizeof(*result));
    snprintf(result->archive_path, sizeof(result->archive_path), "%s", archive_path);
    snprintf(result->snapshot_id, sizeof(result->snapshot_id), "%s", snapshot_id);
    result->thread_count = frozen.threads.count;
    result->child_count = child_count;
    result->fd_count = fds.count;
    result->region_count = region_count;
    result->archive_bytes = store.bytes_written;
    result->captured_memory_bytes = region_bytes;
    rc = 0;

cleanup:
    if (manifest != NULL) {
        fclose(manifest);
    }
    free(manifest_data);
    free(regions_tsv);
    if (mem_fd >= 0) {
        close(mem_fd);
    }
    twopls_fd_list_free(&fds);
    twopls_map_list_free(&maps);
    thaw_process(&frozen);
    if (rc != 0 && store.fd >= 0) {
        close(store.fd);
        unlink(archive_path);
    }
    return rc;
}
