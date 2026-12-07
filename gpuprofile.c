/* gpuprofile
 * Copyright (c) 2026 Dimitris Gerasimou
 * Licensed under the GNU General Public License v3.
 *
 * Automatically select the GPU the display session runs on, through rules.
 * Makes the discrete GPU the primary one when a configurable rule says it
 * is worth it, and stays out of the way otherwise.
 *
 * On a hybrid laptop the external video outputs are wired to the discrete
 * GPU. While the integrated GPU owns the X screen, external high resolution
 * high refresh monitors become laggy. Driving them on the dGPU resolves
 * this, but the GPU never reaches the low-power idle states.
 *
 * This utility decides which card X should run on, based on the rule and
 * hardware setup (AC power, external monitors), then writes the decision
 * as an xorg fragment before X starts. Thus no daemon is required,
 * no session is torn down, no modules unloaded, at the cost of the GPU
 * assignment being tied to life of the X server.
 *
 * Wayland compositors take the same decision as a device list instead
 * (WLR_DRM_DEVICES, AQ_DRM_DEVICES), which `drm-devices` prints.
 *
 * To understand everything, start reading main().
 */

#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef VERSION
#define VERSION "unknown"
#endif

#ifndef CONFIG_PATH
#define CONFIG_PATH "/etc/gpuprofile.conf"
#endif

#ifndef SNIPPET_PATH
#define SNIPPET_PATH "/etc/X11/xorg.conf.d/10-gpuprofile.conf"
#endif

/* A mode staged by `once`, for X and Wayland alike; gone at reboot. */
#ifndef ONCE_PATH
#define ONCE_PATH "/run/gpuprofile-once"
#endif

#ifndef SYS_PCI_DIR
#define SYS_PCI_DIR "/sys/bus/pci/devices"
#endif

#ifndef SYS_DRM_DIR
#define SYS_DRM_DIR "/sys/class/drm"
#endif

#ifndef DEV_DRI_DIR
#define DEV_DRI_DIR "/dev/dri"
#endif

#ifndef SYS_POWER_DIR
#define SYS_POWER_DIR "/sys/class/power_supply"
#endif

#ifndef SYSTEMD_SYSTEM_DIR
#define SYSTEMD_SYSTEM_DIR "/etc/systemd/system"
#endif

#define STRMAX  128
#define SLOTMAX 16

typedef enum {
	RULE_BOTH = 0,
	RULE_EITHER,
	RULE_AC,
	RULE_EXTERNAL,
	RULE_ALWAYS,
} Rule;

typedef enum {
	MODE_HYBRID = 0,
	MODE_AUTO,
	MODE_DGPU,
} Mode;

typedef struct {
	Mode mode;
	Mode once;     /* what `once` staged, used instead of mode */
	int has_once;
	Rule rule;
	char display_manager[STRMAX];
	char busid[STRMAX];
	char driver[STRMAX];
} Config;

typedef struct {
	char slot[SLOTMAX];   /* PCI slot */
	char busid[STRMAX];   /* Xorg BusID */
	char driver[STRMAX];  /* bound kernel driver */
	int found;

	/* leaving this out entirely turns the internal display off. */
	char igpu_busid[STRMAX];
	char igpu_slot[SLOTMAX];
	int igpu_found;
} Gpu;

static int verbose;
static const char *prog = "gpuprofile";

static const char *const internal_connectors[] = {
	"eDP", "LVDS", "DSI", "Writeback", NULL,
};

static void warn_(const char *fmt, ...);
static void vinfo(const char *fmt, ...);
static char *trim(char *s);
static int read_line(const char *path, char *buf, size_t bufsz);
static int joinpath(char *buf, size_t bufsz, const char *dir, const char *name);
static int copy_str(char *dst, size_t dstsz, const char *src);

static const char *mode_name(Mode m);
static const char *mode_blurb(Mode m);
static int parse_mode(const char *s, Mode *out);
static const char *rule_name(Rule r);
static const char *rule_blurb(Rule r);
static int parse_rule(const char *s, Rule *out);
static void config_defaults(Config *cfg);
static void config_load(Config *cfg, const char *path);
static int config_set_mode(const char *path, Mode mode);

static int detect_gpu(Gpu *gpu);
static int detect_ac(void);
static int is_pci_slot(const char *s);
static int connector_slot(const char *conn_dir, char *slot, size_t slotsz);
static int drm_node(const char *slot, char *node, size_t nodesz);
static int count_external(const char *slot);

static int snippet_write(const Gpu *gpu, const char *driver);
static int snippet_remove(void);
static int snippet_present(void);

static int dm_resolve(const char *override, char *unit, size_t unitsz);
static int dm_restart(const char *unit);

static int rule_satisfied(Rule r, int ac, int ext);
static int gpu_suspended(const Gpu *gpu);
static int evaluate(const Config *cfg, Gpu *gpu, int *ac, int *ext, int probe);
static void once_load(Config *cfg);
static int running(const Gpu *gpu, const char **session);
static int act_refresh(const Config *cfg, int dry_run);
static int act_status(const Config *cfg, const char *path, int porcelain);
static int act_drm_devices(const Config *cfg);
static int act_restart(const Config *cfg);
static int act_mode(Config *cfg, const char *path, const char *want);
static int act_once(const Config *cfg, const char *want);
static void hint_apply(void);
static int need_root(const char *what);
static void usage(void);

static void
warn_(const char *fmt, ...)
{
	va_list ap;
	int saved = errno;

	fprintf(stderr, "%s: ", prog);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);

	if (fmt[0] && fmt[strlen(fmt) - 1] == ':')
		fprintf(stderr, " %s", strerror(saved));
	fputc('\n', stderr);
}

static void
vinfo(const char *fmt, ...)
{
	va_list ap;

	if (!verbose)
		return;

	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

static char *
trim(char *s)
{
	char *end;

	while (*s && isspace((unsigned char)*s))
		s++;
	if (!*s)
		return s;

	end = s + strlen(s) - 1;
	while (end > s && isspace((unsigned char)*end))
		*end-- = '\0';

	return s;
}

static int
read_line(const char *path, char *buf, size_t bufsz)
{
	FILE *f;

	if (!(f = fopen(path, "r")))
		return -1;

	if (!fgets(buf, (int)bufsz, f)) {
		fclose(f);
		return -1;
	}
	fclose(f);

	buf[strcspn(buf, "\n")] = '\0';
	return 0;
}

/* A truncated path names a different file, so callers must not use one. */
static int
joinpath(char *buf, size_t bufsz, const char *dir, const char *name)
{
	int n = snprintf(buf, bufsz, "%s/%s", dir, name);

	return (n < 0 || (size_t)n >= bufsz) ? -1 : 0;
}

static int
copy_str(char *dst, size_t dstsz, const char *src)
{
	size_t len = strlen(src);

	if (len >= dstsz)
		return -1;

	memcpy(dst, src, len + 1);
	return 0;
}

static const char *
mode_name(Mode m)
{
	switch (m) {
	case MODE_AUTO: return "auto";
	case MODE_DGPU: return "dgpu";
	default:        return "hybrid";
	}
}

static const char *
mode_blurb(Mode m)
{
	switch (m) {
	case MODE_AUTO: return "let the rule below decide";
	case MODE_DGPU: return "always use the discrete GPU";
	default:        return "always keep the integrated GPU";
	}
}

static int
parse_mode(const char *s, Mode *out)
{
	if (!strcmp(s, "hybrid")) { *out = MODE_HYBRID; return 0; }
	if (!strcmp(s, "auto"))   { *out = MODE_AUTO;   return 0; }
	if (!strcmp(s, "dgpu"))   { *out = MODE_DGPU;   return 0; }
	return -1;
}

static const char *
rule_blurb(Rule r)
{
	switch (r) {
	case RULE_EITHER:   return "on mains OR an external display attached";
	case RULE_AC:       return "on mains power";
	case RULE_EXTERNAL: return "an external display attached";
	case RULE_ALWAYS:   return "always";
	default:            return "on mains AND an external display attached";
	}
}

static const char *
rule_name(Rule r)
{
	switch (r) {
	case RULE_EITHER:   return "either";
	case RULE_AC:       return "ac";
	case RULE_EXTERNAL: return "external";
	case RULE_ALWAYS:   return "always";
	default:            return "both";
	}
}

static int
parse_rule(const char *s, Rule *out)
{
	if (!strcmp(s, "both"))     { *out = RULE_BOTH;     return 0; }
	if (!strcmp(s, "either"))   { *out = RULE_EITHER;   return 0; }
	if (!strcmp(s, "ac"))       { *out = RULE_AC;       return 0; }
	if (!strcmp(s, "external")) { *out = RULE_EXTERNAL; return 0; }
	if (!strcmp(s, "always"))   { *out = RULE_ALWAYS;   return 0; }
	return -1;
}

static void
config_defaults(Config *cfg)
{
	cfg->mode = MODE_HYBRID;
	cfg->rule = RULE_BOTH;
	copy_str(cfg->display_manager, sizeof(cfg->display_manager), "auto");
	copy_str(cfg->busid, sizeof(cfg->busid), "auto");
	copy_str(cfg->driver, sizeof(cfg->driver), "auto");
}

static void
config_load(Config *cfg, const char *path)
{
	FILE *f;
	char line[256];
	unsigned int lineno = 0;

	if (!(f = fopen(path, "r"))) {
		if (errno != ENOENT)
			warn_("cannot read %s:", path);
		return;
	}

	while (fgets(line, sizeof(line), f)) {
		char *key, *value, *eq, *hash;

		lineno++;

		if ((hash = strchr(line, '#')))
			*hash = '\0';
		if (!(eq = strchr(line, '=')))
			continue;

		*eq = '\0';
		key = trim(line);
		value = trim(eq + 1);
		if (!*key || !*value)
			continue;

		if (!strcmp(key, "mode")) {
			if (parse_mode(value, &cfg->mode) < 0)
				warn_("%s:%u: unknown mode \"%s\" "
				      "(want hybrid, auto or dgpu)", path, lineno, value);
		} else if (!strcmp(key, "rule")) {
			if (parse_rule(value, &cfg->rule) < 0)
				warn_("%s:%u: unknown rule \"%s\"", path, lineno, value);
		} else if (!strcmp(key, "display_manager")) {
			copy_str(cfg->display_manager, sizeof(cfg->display_manager), value);
		} else if (!strcmp(key, "busid")) {
			copy_str(cfg->busid, sizeof(cfg->busid), value);
		} else if (!strcmp(key, "driver")) {
			copy_str(cfg->driver, sizeof(cfg->driver), value);
		} else {
			warn_("%s:%u: unknown setting \"%s\"", path, lineno, key);
		}
	}

	fclose(f);
}

/* Rewrites the file with `mode` set, preserving every other line. */
static int
config_set_mode(const char *path, Mode mode)
{
	FILE *in, *out;
	char tmp[PATH_MAX], line[256];
	int replaced = 0;

	if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp)) {
		warn_("config path too long");
		return -1;
	}

	if (!(out = fopen(tmp, "w"))) {
		warn_("cannot write %s:", tmp);
		return -1;
	}

	if ((in = fopen(path, "r"))) {
		while (fgets(line, sizeof(line), in)) {
			char probe[256], *eq, *hash;

			copy_str(probe, sizeof(probe), line);
			if ((hash = strchr(probe, '#')))
				*hash = '\0';

			if ((eq = strchr(probe, '='))) {
				*eq = '\0';
				if (!strcmp(trim(probe), "mode")) {
					fprintf(out, "mode = %s\n", mode_name(mode));
					replaced = 1;
					continue;
				}
			}
			fputs(line, out);
		}
		fclose(in);
	}

	if (!replaced)
		fprintf(out, "mode = %s\n", mode_name(mode));

	if (fclose(out) != 0 || rename(tmp, path) != 0) {
		warn_("cannot update %s:", path);
		unlink(tmp);
		return -1;
	}

	return 0;
}

/*
 * The discrete GPU is the PCI display device the firmware did not mark
 * boot_vga. Detecting it means the generated fragment is correct without
 * hardcoding a BusID or a driver name.
 */
static int
detect_gpu(Gpu *gpu)
{
	DIR *d;
	const struct dirent *de;

	memset(gpu, 0, sizeof(*gpu));

	if (!(d = opendir(SYS_PCI_DIR))) {
		warn_("cannot open %s:", SYS_PCI_DIR);
		return -1;
	}

	while ((de = readdir(d))) {
		char path[PATH_MAX], buf[64], target[PATH_MAX];
		unsigned int bus, dev, func;
		ssize_t n;
		int boot_vga = 0;

		if (de->d_name[0] == '.')
			continue;

		if (joinpath(path, sizeof(path), SYS_PCI_DIR, de->d_name) < 0)
			continue;
		if (strlen(path) + sizeof("/boot_vga") >= sizeof(path))
			continue;

		/* PCI class 0x03xxxx is a display controller. */
		snprintf(buf, sizeof(buf), "%s", "");
		{
			char classp[PATH_MAX];

			if (joinpath(classp, sizeof(classp), path, "class") < 0)
				continue;
			if (read_line(classp, buf, sizeof(buf)) < 0)
				continue;
			if (strncmp(buf, "0x03", 4) != 0)
				continue;
		}

		{
			char bootp[PATH_MAX];

			if (joinpath(bootp, sizeof(bootp), path, "boot_vga") == 0
			    && read_line(bootp, buf, sizeof(buf)) == 0
			    && !strcmp(buf, "1"))
				boot_vga = 1;
		}

		if (boot_vga) {
			if (sscanf(de->d_name, "%*x:%x:%x.%x", &bus, &dev, &func) == 3) {
				snprintf(gpu->igpu_busid, sizeof(gpu->igpu_busid),
				         "PCI:%u:%u:%u", bus, dev, func);
				copy_str(gpu->igpu_slot, sizeof(gpu->igpu_slot), de->d_name);
				gpu->igpu_found = 1;
			}
			continue;
		}

		if (copy_str(gpu->slot, sizeof(gpu->slot), de->d_name) < 0)
			continue;

		/* Xorg wants the BusID in decimal; the slot name is hex. */
		if (sscanf(de->d_name, "%*x:%x:%x.%x", &bus, &dev, &func) == 3)
			snprintf(gpu->busid, sizeof(gpu->busid), "PCI:%u:%u:%u",
			         bus, dev, func);

		{
			char drvp[PATH_MAX];

			if (joinpath(drvp, sizeof(drvp), path, "driver") == 0
			    && (n = readlink(drvp, target, sizeof(target) - 1)) > 0) {
				const char *base;

				target[n] = '\0';
				base = strrchr(target, '/');
				copy_str(gpu->driver, sizeof(gpu->driver),
				         base ? base + 1 : target);
			}
		}

		gpu->found = 1;

		/* Do not stop here: the integrated device may still be ahead
		 * of us in the directory order.
		 */
	}
	closedir(d);

	if (!gpu->found) {
		vinfo("no discrete GPU found");
		return -1;
	}

	vinfo("discrete GPU: %s (%s) driver=%s", gpu->slot, gpu->busid,
	      gpu->driver[0] ? gpu->driver : "none");
	if (gpu->igpu_found)
		vinfo("integrated GPU: %s", gpu->igpu_busid);
	else
		vinfo("no integrated GPU found; internal panel may stay dark");
	return 0;
}

/* 1 on mains, 0 on battery, -1 where there is no mains supply at all. */
static int
detect_ac(void)
{
	DIR *d;
	const struct dirent *de;
	int have_mains = 0, online = 0;

	if (!(d = opendir(SYS_POWER_DIR)))
		return -1;

	while ((de = readdir(d))) {
		char dir[PATH_MAX], path[PATH_MAX], buf[64];

		if (de->d_name[0] == '.')
			continue;
		if (joinpath(dir, sizeof(dir), SYS_POWER_DIR, de->d_name) < 0)
			continue;
		if (joinpath(path, sizeof(path), dir, "type") < 0)
			continue;
		if (read_line(path, buf, sizeof(buf)) < 0 || strcmp(buf, "Mains"))
			continue;

		have_mains = 1;

		if (joinpath(path, sizeof(path), dir, "online") == 0
		    && read_line(path, buf, sizeof(buf)) == 0 && !strcmp(buf, "1"))
			online = 1;
	}
	closedir(d);

	return have_mains ? online : -1;
}

static int
is_pci_slot(const char *s)
{
	unsigned int dom, bus, dev, func;
	char tail;

	return sscanf(s, "%x:%x:%x.%x%c", &dom, &bus, &dev, &func, &tail) == 4;
}

/*
 * The PCI slot that owns a DRM connector.
 *
 * A connector's own `device` link points at the DRM card, not at the PCI
 * device, so it cannot be read directly. Resolving the connector's real
 * path gives the whole device chain instead, and its last PCI-shaped
 * component is the GPU the connector hangs off.
 */
static int
connector_slot(const char *conn_dir, char *slot, size_t slotsz)
{
	char resolved[PATH_MAX], found[SLOTMAX] = "";
	char *saveptr = NULL, *tok;

	if (!realpath(conn_dir, resolved))
		return -1;

	for (tok = strtok_r(resolved, "/", &saveptr); tok;
	     tok = strtok_r(NULL, "/", &saveptr)) {
		if (is_pci_slot(tok))
			copy_str(found, sizeof(found), tok);
	}

	if (!found[0])
		return -1;

	return copy_str(slot, slotsz, found);
}

/* The card node ("/dev/dri/cardN") of PCI device 'slot'. Numbering can
 * change between boots, so it is looked up each time. */
static int
drm_node(const char *slot, char *node, size_t nodesz)
{
	DIR *d;
	const struct dirent *de;
	int ret = -1;

	if (!(d = opendir(SYS_DRM_DIR)))
		return -1;

	while ((de = readdir(d))) {
		char card[PATH_MAX], owner[SLOTMAX];

		if (strncmp(de->d_name, "card", 4) || strchr(de->d_name, '-'))
			continue;
		if (joinpath(card, sizeof(card), SYS_DRM_DIR, de->d_name) < 0)
			continue;
		if (connector_slot(card, owner, sizeof(owner)) < 0 || strcmp(owner, slot))
			continue;

		if (snprintf(node, nodesz, DEV_DRI_DIR "/%s", de->d_name) < (int)nodesz)
			ret = 0;
		break;
	}
	closedir(d);

	return ret;
}

static int
count_external(const char *slot)
{
	DIR *d;
	const struct dirent *de;
	int count = 0;

	if (!(d = opendir(SYS_DRM_DIR))) {
		warn_("cannot open %s:", SYS_DRM_DIR);
		return 0;
	}

	while ((de = readdir(d))) {
		char conn[PATH_MAX], path[PATH_MAX], buf[64];
		int internal = 0;

		if (strncmp(de->d_name, "card", 4) || !strchr(de->d_name, '-'))
			continue;

		for (const char *const *p = internal_connectors; *p; p++)
			if (strstr(de->d_name, *p))
				internal = 1;
		if (internal)
			continue;

		if (joinpath(conn, sizeof(conn), SYS_DRM_DIR, de->d_name) < 0)
			continue;

		if (slot) {
			char owner[SLOTMAX];

			if (connector_slot(conn, owner, sizeof(owner)) < 0)
				continue;
			if (strcmp(owner, slot))
				continue;
		}

		if (joinpath(path, sizeof(path), conn, "status") < 0)
			continue;
		if (read_line(path, buf, sizeof(buf)) < 0)
			continue;

		if (!strcmp(buf, "connected")) {
			vinfo("external display: %s", de->d_name);
			count++;
		}
	}
	closedir(d);

	return count;
}

static int
snippet_write(const Gpu *gpu, const char *driver)
{
	FILE *f;
	char tmp[PATH_MAX];

	if (!gpu->found || !gpu->busid[0]) {
		warn_("refusing to write a layout with no GPU BusID");
		return -1;
	}

	if (snprintf(tmp, sizeof(tmp), "%s.tmp", SNIPPET_PATH) >= (int)sizeof(tmp))
		return -1;

	if (!(f = fopen(tmp, "w"))) {
		warn_("cannot write %s:", tmp);
		return -1;
	}

	fprintf(f,
	        "# Generated by gpuprofile. Do not edit; it is rewritten.\n"
	        "\n"
	        "Section \"ServerLayout\"\n"
	        "\tIdentifier \"layout\"\n"
	        "\tScreen 0 \"gpuprofile\"\n");

	/* The built-in panel hangs off the integrated GPU, so it has to stay
	 * in the layout even though it drives no screen of its own. Without
	 * this it is not a provider at all, and the internal display goes
	 * dark the moment the discrete GPU takes over.
	 */
	if (gpu->igpu_found)
		fprintf(f, "\tInactive \"igpu\"\n");

	fprintf(f,
	        "EndSection\n"
	        "\n"
	        "Section \"Device\"\n"
	        "\tIdentifier \"gpuprofile\"\n"
	        "\tDriver \"%s\"\n"
	        "\tBusID \"%s\"\n"
	        "EndSection\n"
	        "\n"
	        "Section \"Screen\"\n"
	        "\tIdentifier \"gpuprofile\"\n"
	        "\tDevice \"gpuprofile\"\n"
	        "\tOption \"AllowEmptyInitialConfiguration\"\n"
	        "EndSection\n",
	        driver, gpu->busid);

	if (gpu->igpu_found)
		fprintf(f,
		        "\n"
		        "Section \"Device\"\n"
		        "\tIdentifier \"igpu\"\n"
		        "\tDriver \"modesetting\"\n"
		        "\tBusID \"%s\"\n"
		        "EndSection\n"
		        "\n"
		        "Section \"Screen\"\n"
		        "\tIdentifier \"igpu\"\n"
		        "\tDevice \"igpu\"\n"
		        "EndSection\n",
		        gpu->igpu_busid);

	/* Rename rather than write in place, so Xorg can never read a
	 * half-written config if it starts while this runs.
	 */
	if (fclose(f) != 0 || rename(tmp, SNIPPET_PATH) != 0) {
		warn_("cannot install %s:", SNIPPET_PATH);
		unlink(tmp);
		return -1;
	}

	vinfo("wrote %s (Driver \"%s\", BusID \"%s\")", SNIPPET_PATH, driver,
	      gpu->busid);
	return 0;
}

static int
snippet_remove(void)
{
	if (unlink(SNIPPET_PATH) != 0 && errno != ENOENT) {
		warn_("cannot remove %s:", SNIPPET_PATH);
		return -1;
	}

	vinfo("%s absent", SNIPPET_PATH);
	return 0;
}

static int
snippet_present(void)
{
	return access(SNIPPET_PATH, F_OK) == 0;
}

/* --- display manager ------------------------------------------------ */

/* Display managers that do not install the display-manager.service alias
 * have to be looked up by name.
 */
static const char *const known_dms[] = {
	"ly.service", "greetd.service", "sddm.service", "gdm.service",
	"lightdm.service", "lxdm.service", "xdm.service", "emptty.service",
	NULL,
};

static int
dm_resolve(const char *override, char *unit, size_t unitsz)
{
	char link[PATH_MAX], target[PATH_MAX];
	ssize_t n;

	if (override && *override && strcmp(override, "auto")) {
		return copy_str(unit, unitsz, override);
	}

	/* The standard mechanism: exactly one unit answers to this alias. */
	if (joinpath(link, sizeof(link), SYSTEMD_SYSTEM_DIR,
	             "display-manager.service") == 0
	    && (n = readlink(link, target, sizeof(target) - 1)) > 0) {
		const char *base;

		target[n] = '\0';
		base = strrchr(target, '/');
		return copy_str(unit, unitsz, base ? base + 1 : target);
	}

	for (const char *const *u = known_dms; *u; u++) {
		char cmd[PATH_MAX], out[64] = "";
		FILE *p;

		snprintf(cmd, sizeof(cmd), "systemctl is-enabled %s 2>/dev/null", *u);
		if (!(p = popen(cmd, "r")))
			continue;
		if (fgets(out, sizeof(out), p))
			out[strcspn(out, "\n")] = '\0';
		pclose(p);

		if (!strncmp(out, "enabled", 7))
			return copy_str(unit, unitsz, *u);
	}

	return -1;
}

static int
dm_restart(const char *unit)
{
	pid_t pid;
	int status;

	if ((pid = fork()) < 0) {
		warn_("fork:");
		return -1;
	}

	if (pid == 0) {
		execlp("systemctl", "systemctl", "restart", unit, (char *)NULL);
		_exit(127);
	}

	if (waitpid(pid, &status, 0) < 0)
		return -1;

	if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
		return 0;

	warn_("systemctl restart %s failed", unit);
	return -1;
}

/* `ac` is -1 where the machine has no battery */
static int
rule_satisfied(Rule r, int ac, int ext)
{
	int on_ac = (ac != 0);
	int has_ext = (ext > 0);

	switch (r) {
	case RULE_ALWAYS:   return 1;
	case RULE_AC:       return on_ac;
	case RULE_EXTERNAL: return has_ext;
	case RULE_EITHER:   return on_ac || has_ext;
	default:            return on_ac && has_ext;
	}
}

/* Reading runtime_status does not resume the device. */
static int
gpu_suspended(const Gpu *gpu)
{
	char path[PATH_MAX], buf[32];

	if (!gpu->slot[0])
		return 0;
	if (snprintf(path, sizeof(path), "%s/%s/power/runtime_status",
	             SYS_PCI_DIR, gpu->slot) >= (int)sizeof(path))
		return 0;
	if (read_line(path, buf, sizeof(buf)) < 0)
		return 0;

	return !strcmp(buf, "suspended");
}

/*
 * Returns 1 (dgpu), 0 (hybrid), or -1 when the answer depends on the
 * external display count and probing it would wake a suspended dGPU.
 * With probe set, displays are always queried and -1 is never returned.
 */
static int
evaluate(const Config *cfg, Gpu *gpu, int *ac, int *ext, int probe)
{
	detect_gpu(gpu);

	if (cfg->busid[0] && strcmp(cfg->busid, "auto")) {
		if (copy_str(gpu->busid, sizeof(gpu->busid), cfg->busid) == 0)
			gpu->found = 1;
	}

	*ac = detect_ac();

	if (!probe && gpu_suspended(gpu)) {
		vinfo("discrete GPU suspended; not probing displays");
		*ext = -1;
	} else {
		*ext = gpu->found ? count_external(gpu->slot) : 0;
		vinfo("external displays on the discrete GPU: %d", *ext);
	}

	if (!gpu->found)
		return 0;

	switch (cfg->has_once ? cfg->once : cfg->mode) {
	case MODE_HYBRID: return 0;
	case MODE_DGPU:   return 1;
	default:
		if (*ext < 0) {
			int lo = rule_satisfied(cfg->rule, *ac, 0);

			return lo == rule_satisfied(cfg->rule, *ac, 1) ? lo : -1;
		}
		return rule_satisfied(cfg->rule, *ac, *ext);
	}
}

static int
act_refresh(const Config *cfg, int dry_run)
{
	Gpu gpu;
	int ac, ext, engage;

	engage = evaluate(cfg, &gpu, &ac, &ext, 1);

	vinfo("mode=%s rule=%s ac=%d external=%d -> %s", mode_name(cfg->mode),
	      rule_name(cfg->rule), ac, ext, engage ? "dgpu" : "hybrid");

	if (dry_run) {
		printf("Mode        %s\n", mode_name(cfg->mode));
		if (cfg->mode == MODE_AUTO)
			printf("Rule        %s (%s)\n", rule_name(cfg->rule),
			       rule_blurb(cfg->rule));
		printf("Power       %s\n",
		       ac < 0 ? "no battery" : (ac ? "on mains" : "on battery"));
		printf("External    %d display%s\n", ext, ext == 1 ? "" : "s");
		printf("\nWould use   %s\n",
		       engage ? "discrete GPU" : "integrated GPU (hybrid)");
		return 0;
	}

	if (unlink(ONCE_PATH) == 0)
		vinfo("dropped the mode staged with once");

	if (engage) {
		const char *driver = cfg->driver;

		if (!driver[0] || !strcmp(driver, "auto"))
			driver = gpu.driver[0] ? gpu.driver : "nvidia";

		return snippet_write(&gpu, driver);
	}

	return snippet_remove();
}

/*
 * Prints the DRM device list for a wlroots or aquamarine compositor, the
 * GPU to render on first. Probes like refresh: before the compositor runs,
 * the dGPU may be suspended with a display plugged in.
 */
static int
act_drm_devices(const Config *cfg)
{
	char dnode[PATH_MAX], inode[PATH_MAX];
	Gpu gpu;
	int ac, ext, engage;

	engage = evaluate(cfg, &gpu, &ac, &ext, 1);

	if (!gpu.found || !gpu.igpu_found) {
		warn_("needs both an integrated and a discrete GPU");
		return 1;
	}
	if (drm_node(gpu.slot, dnode, sizeof(dnode)) < 0
	    || drm_node(gpu.igpu_slot, inode, sizeof(inode)) < 0) {
		warn_("no DRM card node for one of the GPUs");
		return 1;
	}

	vinfo("mode=%s rule=%s ac=%d external=%d -> %s", mode_name(cfg->mode),
	      rule_name(cfg->rule), ac, ext, engage > 0 ? "dgpu" : "hybrid");

	if (engage > 0)
		printf("%s:%s\n", dnode, inode);
	else
		printf("%s:%s\n", inode, dnode);

	return 0;
}

static void
once_load(Config *cfg)
{
	char buf[16];
	Mode m;

	if (read_line(ONCE_PATH, buf, sizeof(buf)) == 0 && parse_mode(trim(buf), &m) == 0
	    && m != MODE_AUTO) {
		cfg->once = m;
		cfg->has_once = 1;
	}
}

/* What the running session uses: on Wayland the device list it was started
 * with, which its children inherit; otherwise the staged X layout. Returns
 * 1 for the discrete GPU, 0 for the integrated one, -1 if unknown.
 */
static int
running(const Gpu *gpu, const char **session)
{
	char first[PATH_MAX], node[PATH_MAX], a[PATH_MAX], b[PATH_MAX];
	const char *e, *devs;
	size_t n;

	if ((e = getenv("WAYLAND_DISPLAY")) && *e) {
		*session = "wayland";
		if (!((devs = getenv("AQ_DRM_DEVICES")) && *devs)
		    && !((devs = getenv("WLR_DRM_DEVICES")) && *devs))
			return -1;
		if ((n = strcspn(devs, ":")) >= sizeof(first))
			return -1;
		memcpy(first, devs, n);
		first[n] = '\0';
		if (!gpu->found || drm_node(gpu->slot, node, sizeof(node)) < 0
		    || !realpath(first, a) || !realpath(node, b))
			return -1;
		return strcmp(a, b) == 0;
	}

	*session = (e = getenv("DISPLAY")) && *e ? "x11" : "none";
	return snippet_present();
}

static const char *
gpu_word(int v)
{
	return v < 0 ? "unknown" : v ? "dgpu" : "hybrid";
}

static int
act_status(const Config *cfg, const char *path, int porcelain)
{
	Gpu gpu;
	char unit[STRMAX], ext_s[16] = "";
	const char *session;
	int ac, ext, want, have;

	want = evaluate(cfg, &gpu, &ac, &ext, 0);
	have = running(&gpu, &session);

	/* key=value, one per line, empty when unknown; for scripts */
	if (porcelain) {
		if (ext >= 0)
			snprintf(ext_s, sizeof(ext_s), "%d", ext);
		printf("mode=%s\nrule=%s\nonce=%s\npower=%s\nexternal=%s\n"
		       "dgpu=%s\nigpu=%s\nsession=%s\nrunning=%s\nwanted=%s\nin_sync=%s\n",
		       mode_name(cfg->mode), rule_name(cfg->rule),
		       cfg->has_once ? mode_name(cfg->once) : "",
		       ac < 0 ? "none" : ac ? "mains" : "battery", ext_s,
		       gpu.found ? gpu.busid : "", gpu.igpu_found ? gpu.igpu_busid : "",
		       session, have < 0 ? "" : gpu_word(have), want < 0 ? "" : gpu_word(want),
		       have < 0 || want < 0 ? "" : have == want ? "yes" : "no");
		return 0;
	}

	printf("Configuration  (%s)\n", path);
	printf("  Mode         %-8s %s\n", mode_name(cfg->mode),
	       mode_blurb(cfg->mode));
	if (cfg->mode == MODE_AUTO)
		printf("  Rule         %-8s use the discrete GPU %s\n",
		       rule_name(cfg->rule), rule_blurb(cfg->rule));
	if (cfg->has_once)
		printf("  Once         %-8s staged, until the next refresh or reboot\n",
		       mode_name(cfg->once));

	printf("\nDetected\n");
	if (gpu.found)
		printf("  Discrete     %-14s %s\n", gpu.busid,
		       gpu.driver[0] ? gpu.driver : "no driver bound");
	else
		printf("  Discrete     none found\n");

	if (gpu.igpu_found)
		printf("  Integrated   %s\n", gpu.igpu_busid);
	else
		printf("  Integrated   none found "
		       "(the built-in panel may stay dark)\n");

	printf("  Power        %s\n",
	       ac < 0 ? "no battery" : (ac ? "on mains" : "on battery"));
	if (ext < 0)
		printf("  External     not checked (discrete GPU suspended)\n");
	else
		printf("  External     %d display%s on the discrete GPU\n", ext,
		       ext == 1 ? "" : "s");

	if (dm_resolve(cfg->display_manager, unit, sizeof(unit)) == 0)
		printf("  Display mgr  %s\n", unit);
	else
		printf("  Display mgr  none found\n");

	printf("\nSession        %s\n", session);
	if (have < 0)
		printf("  Running      unknown (not started with '%s drm-devices')\n", prog);
	else
		printf("  Running      %s%s\n",
		       have ? "discrete GPU" : "integrated GPU (hybrid)",
		       strcmp(session, "none") == 0 ? ", as staged for X" : "");
	if (want < 0) {
		printf("  Should be    unknown\n");
		printf("\nNot checked: the rule depends on external displays, and\n"
		       "probing them would wake the suspended discrete GPU. Run\n"
		       "'%s refresh --dry-run' to check anyway.\n", prog);
		return 0;
	}

	printf("  Should be    %s\n",
	       want ? "discrete GPU" : "integrated GPU (hybrid)");

	if (have < 0)
		return 0;
	if (want == have) {
		printf("\nIn sync.\n");
	} else if (strcmp(session, "wayland") == 0) {
		printf("\nOut of sync: log out and back in to apply it.\n");
	} else if (cfg->has_once) {
		printf("\nOut of sync: the staged mode applies at your next login, or now with\n"
		       "    sudo %s restart    (ends the session)\n", prog);
	} else {
		/* The fragment on disk is whatever was last staged. If it no
		 * longer matches the decision - because the hardware or the
		 * config changed since - it has to be rewritten before an X
		 * restart would pick the right one up.
		 */
		printf("\nOut of sync: this session is not using the layout the\n"
		       "configuration now calls for. To bring it in line:\n"
		       "    sudo %s refresh    stage the right layout\n"
		       "    sudo %s restart    apply it now (ends the session)\n"
		       "\nA reboot does both by itself.\n", prog, prog);
	}

	return 0;
}

/* Every staged change needs a new session, so say so in one place. */
static void
hint_apply(void)
{
	printf("Takes effect at your next login. On X, this applies it now and ends\n"
	       "the session:\n"
	       "    sudo %s restart\n", prog);
}

static int
act_once(const Config *cfg, const char *want)
{
	Gpu gpu;
	const char *driver;
	FILE *f;
	Mode m;

	if (parse_mode(want, &m) < 0 || m == MODE_AUTO) {
		warn_("once takes dgpu or hybrid, not \"%s\"", want);
		return 1;
	}

	if (need_root("once") < 0)
		return 1;

	if (m == MODE_HYBRID) {
		if (snippet_remove() < 0)
			return 1;
	} else {
		detect_gpu(&gpu);

		if (cfg->busid[0] && strcmp(cfg->busid, "auto")) {
			if (copy_str(gpu.busid, sizeof(gpu.busid), cfg->busid) < 0) {
				warn_("the configured busid is too long");
				return 1;
			}
			gpu.found = 1;
		}

		if (!gpu.found) {
			warn_("no discrete GPU found");
			return 1;
		}

		driver = cfg->driver;
		if (!driver[0] || !strcmp(driver, "auto"))
			driver = gpu.driver[0] ? gpu.driver : "nvidia";

		if (snippet_write(&gpu, driver) < 0)
			return 1;
	}

	/* drm-devices reads this; X has the fragment */
	if (!(f = fopen(ONCE_PATH, "w")) || fprintf(f, "%s\n", mode_name(m)) < 0
	    || fclose(f) != 0) {
		warn_("cannot write %s:", ONCE_PATH);
		return 1;
	}

	printf("%s staged until the next refresh or reboot; %s is unchanged.\n",
	       m == MODE_DGPU ? "Discrete GPU" : "Hybrid", CONFIG_PATH);
	hint_apply();
	return 0;
}

static int
act_mode(Config *cfg, const char *path, const char *want)
{
	Mode m;

	if (parse_mode(want, &m) < 0) {
		warn_("unknown mode \"%s\" (want hybrid, auto or dgpu)", want);
		return 1;
	}

	if (need_root("mode") < 0)
		return 1;

	if (config_set_mode(path, m) < 0)
		return 1;

	cfg->mode = m;

	if (act_refresh(cfg, 0) < 0)
		return 1;

	printf("Mode set to %s - %s.\n", mode_name(m), mode_blurb(m));
	if (m == MODE_AUTO)
		printf("Rule is %s: use the discrete GPU %s.\n",
		       rule_name(cfg->rule), rule_blurb(cfg->rule));
	hint_apply();

	return 0;
}

static int
act_restart(const Config *cfg)
{
	char unit[STRMAX], reply[16] = "";

	if (need_root("restart") < 0)
		return 1;

	if (dm_resolve(cfg->display_manager, unit, sizeof(unit)) < 0) {
		warn_("cannot determine the display manager; set display_manager in %s",
		      CONFIG_PATH);
		return 1;
	}

	printf("This restarts %s, closing everything in your current session.\n"
	       "Unsaved work will be lost.\n\n", unit);
	printf("Continue? [y/N] ");
	fflush(stdout);

	if (!fgets(reply, sizeof(reply), stdin)
	    || (reply[0] != 'y' && reply[0] != 'Y')) {
		printf("Cancelled; nothing was restarted.\n");
		return 1;
	}

	return dm_restart(unit) < 0 ? 1 : 0;
}

static int
need_root(const char *what)
{
	if (geteuid() != 0) {
		warn_("%s needs root (try: sudo %s %s)", what, prog, what);
		return -1;
	}
	return 0;
}

static void
usage(void)
{
	printf(
"Usage: %s [options] [command]\n"
"\n"
"Chooses which GPU drives the display session. On X the choice is staged\n"
"into an Xorg config fragment; Wayland compositors read it from drm-devices.\n"
"Either way it takes effect at the next login.\n"
"\n"
"Commands:\n"
"  status            Show the mode, what was detected, and whether the\n"
"                    running session matches (default)\n"
"  mode MODE         Set and save the mode:\n"
"                      hybrid  always keep the integrated GPU\n"
"                      auto    let the rule in the config decide\n"
"                      dgpu    always use the discrete GPU\n"
"  once MODE         Stage hybrid or dgpu, without saving it, until the\n"
"                    next refresh or reboot\n"
"  refresh           Re-decide from the saved config and update the\n"
"                    fragment (this is what runs at boot)\n"
"  restart           Restart the display manager so a staged change\n"
"                    applies now, ending the current session\n"
"  drm-devices       Print the GPU device list for a Wayland compositor\n"
"                    (WLR_DRM_DEVICES, AQ_DRM_DEVICES), the chosen GPU\n"
"                    first; no root\n"
"\n"
"Options:\n"
"  --config PATH     Use a different configuration file\n"
"  --dry-run         With refresh, show the decision and change nothing\n"
"  --porcelain       With status, print key=value lines for scripts\n"
"  --verbose         Explain each step on stderr\n"
"  --version         Print version and exit\n"
"  --help            Print this message and exit\n"
"\n"
"Examples:\n"
"  sudo %s mode auto     Follow the rule from now on\n"
"  sudo %s once dgpu     Use the discrete GPU until the next reboot\n"
"  %s refresh --dry-run  See what would be chosen, changing nothing\n"
"  export WLR_DRM_DEVICES=\"$(%s drm-devices)\"\n",
	       prog, prog, prog, prog, prog);
}

enum { OPT_CONFIG = 1000, OPT_DRY_RUN, OPT_PORCELAIN, OPT_VERBOSE, OPT_VERSION, OPT_HELP };

enum { CMD_STATUS, CMD_MODE, CMD_ONCE, CMD_REFRESH, CMD_RESTART, CMD_DRM_DEVICES };

static const struct {
	const char *name;
	int cmd;
	int arg;
} commands[] = {
	{ "status",      CMD_STATUS,      0 },
	{ "mode",        CMD_MODE,        1 },
	{ "once",        CMD_ONCE,        1 },
	{ "refresh",     CMD_REFRESH,     0 },
	{ "restart",     CMD_RESTART,     0 },
	{ "drm-devices", CMD_DRM_DEVICES, 0 },
};

int
main(int argc, char *argv[])
{
	static const struct option longopts[] = {
		{ "config",    required_argument, 0, OPT_CONFIG    },
		{ "dry-run",   no_argument,       0, OPT_DRY_RUN   },
		{ "porcelain", no_argument,       0, OPT_PORCELAIN },
		{ "verbose",   no_argument,       0, OPT_VERBOSE   },
		{ "version",   no_argument,       0, OPT_VERSION   },
		{ "help",      no_argument,       0, OPT_HELP      },
		{ 0, 0, 0, 0 },
	};

	Config cfg;
	const char *path = CONFIG_PATH;
	const char *arg = NULL, *name;
	int cmd = CMD_STATUS, dry_run = 0, porcelain = 0, opt;
	size_t i;

	while ((opt = getopt_long(argc, argv, "", longopts, NULL)) != -1) {
		switch (opt) {
		case OPT_CONFIG:    path = optarg; break;
		case OPT_DRY_RUN:   dry_run = 1;   break;
		case OPT_PORCELAIN: porcelain = 1; break;
		case OPT_VERBOSE:   verbose = 1;   break;

		case OPT_VERSION:
			printf("%s %s\n", prog, VERSION);
			return 0;

		case OPT_HELP:
			usage();
			return 0;

		default:
			fprintf(stderr, "Try '%s --help' for more information.\n", prog);
			return 1;
		}
	}

	if (optind < argc) {
		name = argv[optind++];
		for (i = 0; i < sizeof(commands) / sizeof(*commands); i++)
			if (!strcmp(name, commands[i].name))
				break;
		if (i == sizeof(commands) / sizeof(*commands)) {
			warn_("unknown command \"%s\"", name);
			return 1;
		}
		cmd = commands[i].cmd;
		if (commands[i].arg) {
			if (optind >= argc) {
				warn_("%s needs a mode", name);
				return 1;
			}
			arg = argv[optind++];
		}
	}

	if (optind < argc) {
		warn_("unexpected argument \"%s\"", argv[optind]);
		return 1;
	}
	if (dry_run && cmd != CMD_REFRESH) {
		warn_("--dry-run is for refresh");
		return 1;
	}
	if (porcelain && cmd != CMD_STATUS) {
		warn_("--porcelain is for status");
		return 1;
	}

	config_defaults(&cfg);
	config_load(&cfg, path);

	switch (cmd) {
	case CMD_REFRESH:
		/* --dry-run only reports, so it stays usable without root. */
		if (!dry_run && need_root("refresh") < 0)
			return 1;
		return act_refresh(&cfg, dry_run) < 0 ? 1 : 0;

	case CMD_MODE:
		return act_mode(&cfg, path, arg);

	case CMD_ONCE:
		return act_once(&cfg, arg);

	case CMD_RESTART:
		return act_restart(&cfg);

	case CMD_DRM_DEVICES:
		once_load(&cfg);
		return act_drm_devices(&cfg);

	default:
		once_load(&cfg);
		return act_status(&cfg, path, porcelain);
	}
}
