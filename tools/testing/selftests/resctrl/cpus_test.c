// SPDX-License-Identifier: GPL-2.0
/*
 * CPU assignment test: "cpus" and "cpus_list" resctrl group files
 *
 * Copyright (C) 2026 NVIDIA Corporation
 *
 * Author:
 *    Richard Cheng <icheng@nvidia.com>
 */
#include "resctrl.h"
#include <ctype.h>
#include <limits.h>

#define CPUS_MASK_PATH		RESCTRL_PATH "/cpus"
#define CPUS_LIST_PATH		RESCTRL_PATH "/cpus_list"
#define ONLINE_CPUS_PATH	"/sys/devices/system/cpu/online"

#define LONG_BITS		(8 * sizeof(unsigned long))

/*
 * read_first_line - Read the first line of @path into a malloc'd buffer
 *
 * Return: the line including any trailing newline, or NULL on failure.
 * The caller frees the returned buffer.
 */
static char *read_first_line(const char *path)
{
	char *line = NULL;
	size_t len = 0;
	FILE *fp;

	fp = fopen(path, "r");
	if (!fp) {
		ksft_perror(path);
		return NULL;
	}

	if (getline(&line, &len, fp) < 0) {
		ksft_print_msg("Could not read '%s'\n", path);
		free(line);
		line = NULL;
	}
	fclose(fp);

	return line;
}

/*
 * parse_cpulist - Parse a CPU list in the kernel's "%*pbl" format
 * @str:	List such as "0-3,8,10-11", optionally newline terminated.
 *		An empty list is valid and sets no bits.
 * @bitmap:	Bitmap of @nlongs unsigned longs to set, or NULL to only
 *		report the highest CPU number so the caller can size it.
 * @nlongs:	Number of unsigned longs in @bitmap.
 * @max_cpu:	Set to the highest CPU number in the list, or -1 if empty.
 *
 * Return: 0 on success, -1 on a malformed list or a CPU beyond @bitmap.
 */
static int parse_cpulist(const char *str, unsigned long *bitmap,
			 unsigned int nlongs, long *max_cpu)
{
	const char *p = str;
	unsigned long first, last, cpu;
	char *end;

	*max_cpu = -1;
	if (*p == '\0' || *p == '\n')
		return 0;

	for (;;) {
		errno = 0;
		first = strtoul(p, &end, 10);
		if (end == p || errno)
			return -1;
		last = first;

		if (*end == '-') {
			p = end + 1;
			last = strtoul(p, &end, 10);
			if (end == p || errno || last < first)
				return -1;
		}

		if (last > LONG_MAX)
			return -1;
		if (bitmap) {
			if (last >= (unsigned long)nlongs * LONG_BITS)
				return -1;
			for (cpu = first; cpu <= last; cpu++)
				bitmap[cpu / LONG_BITS] |= 1UL << (cpu % LONG_BITS);
		}
		if ((long)last > *max_cpu)
			*max_cpu = last;

		if (*end == ',') {
			p = end + 1;
			continue;
		}
		if (*end == '\0' || *end == '\n')
			return 0;
		return -1;
	}
}

/*
 * parse_cpumask - Parse a CPU mask in the kernel's "%*pb" format
 * @str:	Mask such as "ffff,ffffffff", optionally newline terminated:
 *		comma separated 32-bit hexadecimal words, most significant
 *		word first.
 * @bitmap:	Bitmap of @nlongs unsigned longs to set, or NULL to only
 *		report the highest set bit so the caller can size it.
 * @nlongs:	Number of unsigned longs in @bitmap.
 * @max_cpu:	Set to the highest set bit, or -1 if no bit is set.
 *
 * Return: 0 on success, -1 on a malformed mask or a set bit beyond @bitmap.
 */
static int parse_cpumask(const char *str, unsigned long *bitmap,
			 unsigned int nlongs, long *max_cpu)
{
	unsigned int nwords = 1, len, i, bit;
	unsigned long word, base, cpu;
	const char *p;

	*max_cpu = -1;
	for (p = str; *p != '\0' && *p != '\n'; p++) {
		if (*p == ',')
			nwords++;
	}

	p = str;
	for (i = 0; i < nwords; i++) {
		for (len = 0; isxdigit((unsigned char)p[len]); len++)
			;
		if (len == 0 || len > 8)
			return -1;
		word = strtoul(p, NULL, 16);
		p += len;

		/* Words are printed most significant first */
		base = (unsigned long)(nwords - 1 - i) * 32;
		for (bit = 0; bit < 32; bit++) {
			if (!(word & (1UL << bit)))
				continue;
			cpu = base + bit;
			if (bitmap) {
				if (cpu >= (unsigned long)nlongs * LONG_BITS)
					return -1;
				bitmap[cpu / LONG_BITS] |= 1UL << (cpu % LONG_BITS);
			}
			if ((long)cpu > *max_cpu)
				*max_cpu = cpu;
		}

		if (i + 1 < nwords) {
			if (*p != ',')
				return -1;
			p++;
		}
	}

	if (*p != '\0' && *p != '\n')
		return -1;

	return 0;
}

/*
 * The "cpus" and "cpus_list" files exist in every resource group regardless
 * of which resources are present, so the test does not depend on a resource
 * and only requires both files to be readable in the root group.
 */
static bool cpus_feature_check(const struct resctrl_test *test)
{
	if (access(CPUS_MASK_PATH, R_OK))
		return false;
	if (access(CPUS_LIST_PATH, R_OK))
		return false;

	return true;
}

/*
 * Immediately after mount every online CPU belongs to the default (root)
 * group, so the root group's "cpus_list" must equal the online CPU list.
 * The root group's "cpus" mask must describe the same set of CPUs as its
 * "cpus_list". All three are parsed into bitmaps so the comparisons do not
 * depend on the range or word formatting.
 */
static int cpus_run_test(const struct resctrl_test *test,
			 const struct user_params *uparams)
{
	unsigned long *online_map = NULL, *root_map = NULL, *mask_map = NULL;
	char *online_str, *root_str = NULL, *mask_str = NULL;
	long online_max, root_max, mask_max, max_cpu;
	unsigned int nlongs;
	size_t map_bytes;
	int ret = -1;

	online_str = read_first_line(ONLINE_CPUS_PATH);
	if (!online_str)
		return -1;
	root_str = read_first_line(CPUS_LIST_PATH);
	if (!root_str)
		goto out;
	mask_str = read_first_line(CPUS_MASK_PATH);
	if (!mask_str)
		goto out;

	if (parse_cpulist(online_str, NULL, 0, &online_max)) {
		ksft_print_msg("Malformed CPU list in '%s'\n", ONLINE_CPUS_PATH);
		goto out;
	}
	if (parse_cpulist(root_str, NULL, 0, &root_max)) {
		ksft_print_msg("Malformed CPU list in '%s'\n", CPUS_LIST_PATH);
		goto out;
	}
	if (parse_cpumask(mask_str, NULL, 0, &mask_max)) {
		ksft_print_msg("Malformed CPU mask in '%s'\n", CPUS_MASK_PATH);
		goto out;
	}

	max_cpu = online_max > root_max ? online_max : root_max;
	if (mask_max > max_cpu)
		max_cpu = mask_max;
	nlongs = (max_cpu < 0 ? 0 : max_cpu) / LONG_BITS + 1;
	map_bytes = nlongs * sizeof(*online_map);
	online_map = calloc(nlongs, sizeof(*online_map));
	root_map = calloc(nlongs, sizeof(*root_map));
	mask_map = calloc(nlongs, sizeof(*mask_map));
	if (!online_map || !root_map || !mask_map) {
		ksft_perror("calloc");
		goto out;
	}

	if (parse_cpulist(online_str, online_map, nlongs, &online_max) ||
	    parse_cpulist(root_str, root_map, nlongs, &root_max) ||
	    parse_cpumask(mask_str, mask_map, nlongs, &mask_max))
		goto out;

	online_str[strcspn(online_str, "\n")] = '\0';
	root_str[strcspn(root_str, "\n")] = '\0';
	mask_str[strcspn(mask_str, "\n")] = '\0';

	ret = 0;
	if (memcmp(online_map, root_map, map_bytes)) {
		ksft_print_msg("Root group cpus_list '%s' does not match online CPUs '%s'\n",
			       root_str, online_str);
		ret = 1;
	} else {
		ksft_print_msg("Root group cpus_list matches online CPUs (%s)\n",
			       online_str);
	}

	if (memcmp(mask_map, root_map, map_bytes)) {
		ksft_print_msg("Root group cpus '%s' does not match cpus_list '%s'\n",
			       mask_str, root_str);
		ret = 1;
	} else {
		ksft_print_msg("Root group cpus matches cpus_list (%s)\n",
			       mask_str);
	}
out:
	free(mask_map);
	free(root_map);
	free(online_map);
	free(mask_str);
	free(root_str);
	free(online_str);

	return ret;
}

struct resctrl_test cpus_test = {
	.name = "CPUS",
	.feature_check = cpus_feature_check,
	.run_test = cpus_run_test,
};
