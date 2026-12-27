#!/usr/bin/env python3
"""Apply KernelSU-Next (legacy branch) manual hooks to MMI 4.19 kernel tree.
Only function bodies / new extern declarations are touched: no struct or
exported-symbol prototype changes, so genksyms CRCs stay identical."""
import sys, re, os
root = sys.argv[1]

def patch(path, old, new, count=1):
    p = os.path.join(root, path)
    s = open(p).read()
    n = s.count(old)
    if n != count:
        sys.exit(f"[hooks] {path}: expected {count} match(es), found {n} for:\n{old}")
    s = s.replace(old, new)
    open(p, 'w').write(s)
    print(f"[hooks] patched {path}")

# 1. fs/exec.c: do_execve + compat_do_execve
patch("fs/exec.c",
"""int do_execve(struct filename *filename,
	const char __user *const __user *__argv,
	const char __user *const __user *__envp)
{
	struct user_arg_ptr argv = { .ptr.native = __argv };
	struct user_arg_ptr envp = { .ptr.native = __envp };
	return do_execveat_common(AT_FDCWD, filename, argv, envp, 0);""",
"""#ifdef CONFIG_KSU
__attribute__((hot))
extern int ksu_handle_execveat(int *fd, struct filename **filename_ptr,
				void *argv, void *envp, int *flags);
#endif

int do_execve(struct filename *filename,
	const char __user *const __user *__argv,
	const char __user *const __user *__envp)
{
	struct user_arg_ptr argv = { .ptr.native = __argv };
	struct user_arg_ptr envp = { .ptr.native = __envp };
#ifdef CONFIG_KSU
	ksu_handle_execveat((int *)AT_FDCWD, &filename, &argv, &envp, 0);
#endif
	return do_execveat_common(AT_FDCWD, filename, argv, envp, 0);""")

p = os.path.join(root, "fs/exec.c"); s = open(p).read()
m = re.search(r"static int compat_do_execve\(struct filename \*filename,.*?\n(\treturn do_execveat_common\(AT_FDCWD, filename, argv, envp, 0\);)", s, re.S)
if not m: sys.exit("[hooks] compat_do_execve not found")
s = s[:m.start(1)] + "#ifdef CONFIG_KSU /* 32-bit ksud and 32-on-64 support */\n\tksu_handle_execveat((int *)AT_FDCWD, &filename, &argv, &envp, 0);\n#endif\n" + s[m.start(1):]
open(p, 'w').write(s); print("[hooks] patched fs/exec.c (compat)")

# 2. fs/open.c: faccessat
patch("fs/open.c",
"""SYSCALL_DEFINE3(faccessat, int, dfd, const char __user *, filename, int, mode)
{
	return do_faccessat(dfd, filename, mode);
}""",
"""#ifdef CONFIG_KSU
__attribute__((hot))
extern int ksu_handle_faccessat(int *dfd, const char __user **filename_user,
				int *mode, int *flags);
#endif

SYSCALL_DEFINE3(faccessat, int, dfd, const char __user *, filename, int, mode)
{
#ifdef CONFIG_KSU
	ksu_handle_faccessat(&dfd, &filename, &mode, NULL);
#endif
	return do_faccessat(dfd, filename, mode);
}""")

# 3. fs/read_write.c: read(2) -> init.rc proxy (legacy signature: void ksu_handle_sys_read(unsigned int fd))
patch("fs/read_write.c",
"""SYSCALL_DEFINE3(read, unsigned int, fd, char __user *, buf, size_t, count)
{
	return ksys_read(fd, buf, count);
}""",
"""#ifdef CONFIG_KSU
extern bool ksu_vfs_read_hook __read_mostly;
extern __attribute__((cold)) void ksu_handle_sys_read(unsigned int fd);
#endif

SYSCALL_DEFINE3(read, unsigned int, fd, char __user *, buf, size_t, count)
{
#ifdef CONFIG_KSU
	if (unlikely(ksu_vfs_read_hook))
		ksu_handle_sys_read(fd);
#endif
	return ksys_read(fd, buf, count);
}""")

# 4. fs/stat.c: newfstatat (sucompat) + newfstat return (init.rc size)
patch("fs/stat.c",
"""#if !defined(__ARCH_WANT_STAT64) || defined(__ARCH_WANT_SYS_NEWFSTATAT)
SYSCALL_DEFINE4(newfstatat, int, dfd, const char __user *, filename,
		struct stat __user *, statbuf, int, flag)
{
	struct kstat stat;
	int error;
""",
"""#ifdef CONFIG_KSU
__attribute__((hot))
extern int ksu_handle_stat(int *dfd, const char __user **filename_user,
				int *flags);
extern void ksu_handle_newfstat_ret(unsigned int *fd, struct stat __user **statbuf_ptr);
#endif

#if !defined(__ARCH_WANT_STAT64) || defined(__ARCH_WANT_SYS_NEWFSTATAT)
SYSCALL_DEFINE4(newfstatat, int, dfd, const char __user *, filename,
		struct stat __user *, statbuf, int, flag)
{
	struct kstat stat;
	int error;

#ifdef CONFIG_KSU
	ksu_handle_stat(&dfd, &filename, &flag);
#endif
""")
patch("fs/stat.c",
"""SYSCALL_DEFINE2(newfstat, unsigned int, fd, struct stat __user *, statbuf)
{
	struct kstat stat;
	int error = vfs_fstat(fd, &stat);

	if (!error)
		error = cp_new_stat(&stat, statbuf);

	return error;
}""",
"""SYSCALL_DEFINE2(newfstat, unsigned int, fd, struct stat __user *, statbuf)
{
	struct kstat stat;
	int error = vfs_fstat(fd, &stat);

	if (!error)
		error = cp_new_stat(&stat, statbuf);

#ifdef CONFIG_KSU
	if (!error)
		ksu_handle_newfstat_ret(&fd, &statbuf);
#endif
	return error;
}""")

# 5. kernel/reboot.c: supercall entry
patch("kernel/reboot.c",
"""SYSCALL_DEFINE4(reboot, int, magic1, int, magic2, unsigned int, cmd,
		void __user *, arg)
{
	struct pid_namespace *pid_ns = task_active_pid_ns(current);
	char buffer[256];
	int ret = 0;
""",
"""#ifdef CONFIG_KSU
extern int ksu_handle_sys_reboot(int magic1, int magic2, unsigned int cmd, void __user **arg);
#endif

SYSCALL_DEFINE4(reboot, int, magic1, int, magic2, unsigned int, cmd,
		void __user *, arg)
{
	struct pid_namespace *pid_ns = task_active_pid_ns(current);
	char buffer[256];
	int ret = 0;

#ifdef CONFIG_KSU
	ksu_handle_sys_reboot(magic1, magic2, cmd, &arg);
#endif
""")

# 6. drivers/input/input.c: volume-down safe mode
patch("drivers/input/input.c",
"""void input_event(struct input_dev *dev,
		 unsigned int type, unsigned int code, int value)
{
	unsigned long flags;
""",
"""#ifdef CONFIG_KSU
extern bool ksu_input_hook __read_mostly;
extern __attribute__((cold)) int ksu_handle_input_handle_event(
			unsigned int *type, unsigned int *code, int *value);
#endif

void input_event(struct input_dev *dev,
		 unsigned int type, unsigned int code, int value)
{
	unsigned long flags;

#ifdef CONFIG_KSU
	if (unlikely(ksu_input_hook))
		ksu_handle_input_handle_event(&type, &code, &value);
#endif
""")

# 7. ABI guard: KernelSU-Next's Kbuild adds 'atomic_t filter_count;' to struct
# seccomp (embedded in task_struct) when it can't find it. That would change
# the genksyms CRC of every export touching task_struct and break all vendor
# modules. On 4.19 the field is never used (only with seccomp_filter_release),
# so satisfy the grep with a comment instead.
patch("include/linux/seccomp.h",
"""struct seccomp {
	int mode;
	struct seccomp_filter *filter;
};""",
"""/* KSU-Next ABI guard: atomic_t filter_count; deliberately NOT added (keeps task_struct/CRCs stock) */
struct seccomp {
	int mode;
	struct seccomp_filter *filter;
};""")

# 8. Pre-apply KSU-Next's path_umount backport (its Kbuild seds fs/namespace.c at
# parse time, which races with fs/ being compiled first under -j -> undefined
# path_umount at link). Not exported, so no CRC impact.
patch("fs/namespace.c",
"""static bool is_mnt_ns_file(struct dentry *dentry)
{""",
"""static int can_umount(const struct path *path, int flags)
{
	struct mount *mnt = real_mount(path->mnt);

	if (flags & ~(MNT_FORCE | MNT_DETACH | MNT_EXPIRE | UMOUNT_NOFOLLOW))
		return -EINVAL;
	if (!may_mount())
		return -EPERM;
	if (path->dentry != path->mnt->mnt_root)
		return -EINVAL;
	if (!check_mnt(mnt))
		return -EINVAL;
	if (mnt->mnt.mnt_flags & MNT_LOCKED)
		return -EINVAL;
	if (flags & MNT_FORCE && !capable(CAP_SYS_ADMIN))
		return -EPERM;
	return 0;
}

int path_umount(struct path *path, int flags)
{
	struct mount *mnt = real_mount(path->mnt);
	int ret;

	ret = can_umount(path, flags);
	if (!ret)
		ret = do_umount(mnt, flags);

	/* we mustn't call path_put() as that would clear mnt_expiry_mark */
	dput(path->dentry);
	mntput_no_expire(mnt);
	return ret;
}

static bool is_mnt_ns_file(struct dentry *dentry)
{""")
patch("fs/internal.h",
"extern void __init mnt_init(void);\n",
"extern void __init mnt_init(void);\nint path_umount(struct path *path, int flags);\n")
print("[hooks] all done")
