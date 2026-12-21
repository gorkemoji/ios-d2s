#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fts.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

extern int reboot(int howto);

static int cmd_ls(int argc, char **argv) {
	int longfmt = 0, showall = 0, i = 1;
	while (i < argc && argv[i][0] == '-') {
		for (char *p = argv[i] + 1; *p; p++) {
			if (*p == 'l') longfmt = 1;
			else if (*p == 'a') showall = 1;
		}
		i++;
	}
	const char *def = ".";
	int npaths = argc - i;
	char **paths = npaths > 0 ? argv + i : (char **)&def;
	if (npaths == 0) npaths = 1;
	for (int p = 0; p < npaths; p++) {
		struct stat st;
		if (lstat(paths[p], &st) != 0) { perror(paths[p]); continue; }
		if (!S_ISDIR(st.st_mode)) {
			if (longfmt) printf("%06o %d:%d %10lld %s\n", st.st_mode & 07777, st.st_uid, st.st_gid, (long long)st.st_size, paths[p]);
			else printf("%s\n", paths[p]);
			continue;
		}
		if (npaths > 1) printf("%s:\n", paths[p]);
		DIR *d = opendir(paths[p]);
		if (!d) { perror(paths[p]); continue; }
		struct dirent *de;
		while ((de = readdir(d))) {
			if (!showall && de->d_name[0] == '.') continue;
			if (longfmt) {
				char full[1024];
				snprintf(full, sizeof(full), "%s/%s", paths[p], de->d_name);
				if (lstat(full, &st) == 0)
					printf("%c%04o %4d:%-4d %10lld %s\n",
					    S_ISDIR(st.st_mode) ? 'd' : (S_ISLNK(st.st_mode) ? 'l' : '-'),
					    st.st_mode & 07777, st.st_uid, st.st_gid, (long long)st.st_size, de->d_name);
			} else {
				printf("%s\n", de->d_name);
			}
		}
		closedir(d);
	}
	return 0;
}

static int cmd_du(int argc, char **argv) {
	int maxd = 1, i = 1;
	while (i < argc && argv[i][0] == '-') {
		if (strcmp(argv[i], "-s") == 0) maxd = 0;
		else if (strncmp(argv[i], "-d", 2) == 0) {
			maxd = argv[i][2] ? atoi(argv[i] + 2) : (i + 1 < argc ? atoi(argv[++i]) : 1);
		}
		i++;
	}
	const char *def = ".";
	int npaths = argc - i;
	char **paths = npaths > 0 ? argv + i : (char **)&def;
	if (npaths == 0) npaths = 1;
	char *fts_argv[npaths + 1];
	for (int p = 0; p < npaths; p++) fts_argv[p] = paths[p];
	fts_argv[npaths] = NULL;
	FTS *fts = fts_open(fts_argv, FTS_PHYSICAL | FTS_XDEV, NULL);
	if (!fts) { perror("fts_open"); return 1; }
	FTSENT *e;
	while ((e = fts_read(fts))) {
		if (e->fts_info == FTS_DP) {
			long long sz = (long long)e->fts_number + (long long)e->fts_statp->st_blocks * 512LL;
			if (e->fts_parent) e->fts_parent->fts_number += sz;
			if (e->fts_level <= maxd) {
				printf("%8.1fM\t%s\n", (double)sz / (1024.0 * 1024.0), e->fts_path);
			}
		} else if (e->fts_info == FTS_F || e->fts_info == FTS_SL || e->fts_info == FTS_SLNONE) {
			long long sz = (long long)e->fts_statp->st_blocks * 512LL;
			if (e->fts_parent) e->fts_parent->fts_number += sz;
			if (e->fts_level <= maxd && e->fts_level == 0) {
				printf("%8.1fM\t%s\n", (double)sz / (1024.0 * 1024.0), e->fts_path);
			}
		}
	}
	fts_close(fts);
	return 0;
}

static int rm_rf(const char *path, int rec) {
	struct stat st;
	if (lstat(path, &st) != 0) return errno == ENOENT ? 0 : -1;
	if (!S_ISDIR(st.st_mode)) return unlink(path);
	if (!rec) return rmdir(path);
	DIR *d = opendir(path);
	if (!d) return -1;
	struct dirent *de;
	while ((de = readdir(d))) {
		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
		char full[1024];
		snprintf(full, sizeof(full), "%s/%s", path, de->d_name);
		rm_rf(full, 1);
	}
	closedir(d);
	return rmdir(path);
}

static int cmd_rm(int argc, char **argv) {
	int rec = 0, force = 0, i = 1;
	while (i < argc && argv[i][0] == '-') {
		for (char *p = argv[i] + 1; *p; p++) {
			if (*p == 'r' || *p == 'R') rec = 1;
			else if (*p == 'f') force = 1;
		}
		i++;
	}
	int rc = 0;
	for (; i < argc; i++) {
		if (rm_rf(argv[i], rec) != 0 && !force) { perror(argv[i]); rc = 1; }
	}
	return rc;
}

static int cmd_cat(int argc, char **argv) {
	char buf[8192];
	if (argc < 2) {
		ssize_t n;
		while ((n = read(0, buf, sizeof(buf))) > 0) write(1, buf, n);
		return 0;
	}
	for (int i = 1; i < argc; i++) {
		int fd = open(argv[i], O_RDONLY);
		if (fd < 0) { perror(argv[i]); continue; }
		ssize_t n;
		while ((n = read(fd, buf, sizeof(buf))) > 0) write(1, buf, n);
		close(fd);
	}
	return 0;
}

static int mkdir_p(const char *path) {
	char tmp[1024];
	snprintf(tmp, sizeof(tmp), "%s", path);
	for (char *p = tmp + 1; *p; p++) {
		if (*p == '/') { *p = 0; mkdir(tmp, 0755); *p = '/'; }
	}
	return mkdir(tmp, 0755) == 0 || errno == EEXIST ? 0 : -1;
}

static int cmd_mkdir(int argc, char **argv) {
	int i = 1;
	if (i < argc && strcmp(argv[i], "-p") == 0) i++;
	for (; i < argc; i++) if (mkdir_p(argv[i]) != 0) perror(argv[i]);
	return 0;
}

static int chmod_r(const char *path, mode_t m, int rec) {
	chmod(path, m);
	if (!rec) return 0;
	struct stat st;
	if (lstat(path, &st) != 0 || !S_ISDIR(st.st_mode)) return 0;
	DIR *d = opendir(path);
	if (!d) return 0;
	struct dirent *de;
	while ((de = readdir(d))) {
		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
		char full[1024];
		snprintf(full, sizeof(full), "%s/%s", path, de->d_name);
		chmod_r(full, m, 1);
	}
	closedir(d);
	return 0;
}

static int chown_r(const char *path, uid_t u, gid_t g, int rec) {
	lchown(path, u, g);
	if (!rec) return 0;
	struct stat st;
	if (lstat(path, &st) != 0 || !S_ISDIR(st.st_mode)) return 0;
	DIR *d = opendir(path);
	if (!d) return 0;
	struct dirent *de;
	while ((de = readdir(d))) {
		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
		char full[1024];
		snprintf(full, sizeof(full), "%s/%s", path, de->d_name);
		chown_r(full, u, g, 1);
	}
	closedir(d);
	return 0;
}

static int cmd_chmod(int argc, char **argv) {
	int rec = 0, i = 1;
	if (i < argc && strcmp(argv[i], "-R") == 0) { rec = 1; i++; }
	if (i + 1 >= argc) return 1;
	mode_t m = (mode_t)strtol(argv[i++], NULL, 8);
	for (; i < argc; i++) chmod_r(argv[i], m, rec);
	return 0;
}

static int cmd_chown(int argc, char **argv) {
	int rec = 0, i = 1;
	if (i < argc && strcmp(argv[i], "-R") == 0) { rec = 1; i++; }
	if (i + 1 >= argc) return 1;
	char *spec = argv[i++];
	uid_t u = (uid_t)atoi(spec);
	gid_t g = (gid_t)-1;
	char *col = strchr(spec, ':');
	if (col) g = (gid_t)atoi(col + 1);
	for (; i < argc; i++) chown_r(argv[i], u, g, rec);
	return 0;
}

static int cmd_kill(int argc, char **argv) {
	int sig = SIGTERM, i = 1;
	if (i < argc && argv[i][0] == '-') {
		if (strcmp(argv[i], "-9") == 0) sig = SIGKILL;
		else sig = atoi(argv[i] + 1);
		i++;
	}
	for (; i < argc; i++) kill(atoi(argv[i]), sig);
	return 0;
}

static int cmd_uname(int argc, char **argv) {
	struct utsname u;
	if (uname(&u) != 0) return 1;
	printf("%s %s %s %s %s\n", u.sysname, u.nodename, u.release, u.version, u.machine);
	return 0;
}

static int cmd_id(void) {
	printf("uid=%d gid=%d euid=%d egid=%d\n", (int)getuid(), (int)getgid(), (int)geteuid(), (int)getegid());
	return 0;
}

static int cmd_ln(int argc, char **argv) {
	int sym = 0, force = 0, i = 1;
	while (i < argc && argv[i][0] == '-') {
		for (char *p = argv[i] + 1; *p; p++) {
			if (*p == 's') sym = 1;
			else if (*p == 'f') force = 1;
		}
		i++;
	}
	if (i + 1 >= argc) return 1;
	if (force) unlink(argv[i + 1]);
	return sym ? symlink(argv[i], argv[i + 1]) : link(argv[i], argv[i + 1]);
}

static int cmd_mv(int argc, char **argv) {
	if (argc < 3) return 1;
	return rename(argv[1], argv[2]) == 0 ? 0 : (perror("mv"), 1);
}

static int cmd_reboot(int howto) {
	sync();
	usleep(200000);
	sync();
	return reboot(howto) == 0 ? 0 : (perror("reboot"), 1);
}

static const char *applets[] = { "ls", "du", "rm", "cat", "mkdir", "chmod", "chown", "kill", "uname", "id", "ln", "mv", "reboot", "poweroff", NULL };

int main(int argc, char **argv) {
	const char *base = strrchr(argv[0], '/');
	base = base ? base + 1 : argv[0];
	if (strcmp(base, "d2s-util") == 0 && argc > 1) {
		if (strcmp(argv[1], "--install") == 0) {
			for (int k = 0; applets[k]; k++) {
				char dst[128];
				snprintf(dst, sizeof(dst), "/usr/local/bin/%s", applets[k]);
				unlink(dst);
				symlink("/usr/local/bin/d2s-util", dst);
			}
			return 0;
		}
		base = argv[1];
		argc--;
		argv++;
	}
	if (strcmp(base, "ls") == 0) return cmd_ls(argc, argv);
	if (strcmp(base, "du") == 0) return cmd_du(argc, argv);
	if (strcmp(base, "rm") == 0) return cmd_rm(argc, argv);
	if (strcmp(base, "cat") == 0) return cmd_cat(argc, argv);
	if (strcmp(base, "mkdir") == 0) return cmd_mkdir(argc, argv);
	if (strcmp(base, "chmod") == 0) return cmd_chmod(argc, argv);
	if (strcmp(base, "chown") == 0) return cmd_chown(argc, argv);
	if (strcmp(base, "kill") == 0) return cmd_kill(argc, argv);
	if (strcmp(base, "uname") == 0) return cmd_uname(argc, argv);
	if (strcmp(base, "id") == 0) return cmd_id();
	if (strcmp(base, "ln") == 0) return cmd_ln(argc, argv);
	if (strcmp(base, "mv") == 0) return cmd_mv(argc, argv);
	if (strcmp(base, "reboot") == 0) return cmd_reboot(0);
	if (strcmp(base, "poweroff") == 0) return cmd_reboot(0x08);
	fprintf(stderr, "d2s-util: unknown applet %s\n", base);
	return 1;
}
