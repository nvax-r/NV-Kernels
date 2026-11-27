// SPDX-License-Identifier: GPL-2.0
/*
 * Memory bandwidth domains on CPU-less NUMA nodes
 *
 * A memory bandwidth control or monitor can be scoped to a NUMA node instead
 * of a cache. resctrl then names the schema "MB_NODE" and the monitor
 * directories "mon_NODE_<id>", with the NUMA node id as the domain id.
 *
 * A NUMA node may have no CPUs. No CPU ever comes online in such a node, so
 * its domain cannot be discovered the way the domain of a node with CPUs is.
 * The tests in this file check from user space that the domains of CPU-less
 * nodes are exposed and usable like any other domain.
 */
#include <fcntl.h>

#include "resctrl.h"

#define MB_NODE_SCHEMA		"MB_NODE"
#define MON_NODE_PREFIX		"mon_NODE_"
#define MBM_NODE_ASSIGN_PATH	RESCTRL_PATH "/mbm_NODE_assignments"

#define CPULESS_GRP_PATH	RESCTRL_PATH "/cpuless_test"
#define CPULESS_GRP_SCHEMATA	CPULESS_GRP_PATH "/schemata"
#define CPULESS_GRP_ASSIGN	CPULESS_GRP_PATH "/mbm_NODE_assignments"
#define CPULESS_GRP_MON_DATA	CPULESS_GRP_PATH "/mon_data"

/* The memory bandwidth event counted for a node. */
#define MBM_NODE_EVENT		"mbm_total_bytes"

/* Memory bandwidth percentage written to the domain under test. */
#define CPULESS_TEST_BW		50

/*
 * get_mon_node_ids - Collect the domain ids of the "mon_NODE_<id>" directories
 * @ids:	Set to fill with the domain ids
 *
 * Return: 0 on success, < 0 on error.
 */
static int get_mon_node_ids(struct node_set *ids)
{
	struct dirent *ent;
	unsigned int id;
	int ret = 0;
	DIR *dir;
	int end;

	memset(ids, 0, sizeof(*ids));

	dir = opendir(RESCTRL_PATH "/mon_data");
	if (!dir)
		return -errno;

	while ((ent = readdir(dir))) {
		end = 0;
		if (sscanf(ent->d_name, MON_NODE_PREFIX "%u%n", &id, &end) != 1 ||
		    ent->d_name[end] != '\0')
			continue;

		ret = node_set_add(ids, id);
		if (ret)
			break;
	}

	closedir(dir);

	return ret;
}

/*
 * The tests need a CPU-less node, and that node needs a domain in the
 * "MB_NODE" schema. User space cannot tell which CPU-less nodes are expected
 * to have a domain, that is a property of the hardware, so a CPU-less node
 * without a domain is not a failure.
 */
static bool cpuless_feature_check(const struct resctrl_test *test)
{
	struct node_set cpuless, ctrl;
	unsigned int nid;
	int ret;

	if (!resctrl_resource_exists(test->resource))
		return false;

	ret = get_cpuless_nodes(&cpuless);
	if (ret) {
		ksft_print_msg("Failed to read the NUMA nodes: %s\n", strerror(-ret));
		return false;
	}

	if (!cpuless.count) {
		ksft_print_msg("No CPU-less NUMA node\n");
		return false;
	}

	ret = get_numa_domain_ids(RESCTRL_PATH "/schemata", MB_NODE_SCHEMA, &ctrl);
	if (ret) {
		ksft_print_msg("No node scoped memory bandwidth control: %s\n",
			       strerror(-ret));
		return false;
	}

	for (nid = 0; nid < MAX_NODES; nid++) {
		if (cpuless.has[nid] && ctrl.has[nid])
			return true;
	}

	ksft_print_msg("No CPU-less NUMA node has a memory bandwidth domain\n");

	return false;
}

static const char *view_state(bool have_view, bool has_node)
{
	if (!have_view)
		return "n/a";

	return has_node ? "yes" : "no";
}

/*
 * A CPU-less node with a memory bandwidth domain must be visible everywhere a
 * domain is listed, under the same id: in the "MB_NODE" schema, as a
 * "mon_NODE_<id>" directory and in "mbm_NODE_assignments". Monitoring is
 * optional, the views that the platform does not provide are not compared.
 */
static int cpuless_domain_run_test(const struct resctrl_test *test,
				   const struct user_params *uparams)
{
	struct node_set cpuless, ctrl, mon, assign;
	bool have_mon, have_assign;
	bool in_mon, in_assign;
	unsigned int nid;
	int fail = 0;
	int ret;

	ret = get_cpuless_nodes(&cpuless);
	if (ret)
		return ret;

	ret = get_numa_domain_ids(RESCTRL_PATH "/schemata", MB_NODE_SCHEMA, &ctrl);
	if (ret)
		return ret;

	ret = get_mon_node_ids(&mon);
	if (ret && ret != -ENOENT)
		return ret;
	have_mon = !ret && mon.count;

	ret = get_numa_domain_ids(MBM_NODE_ASSIGN_PATH, NULL, &assign);
	if (ret && ret != -ENOENT)
		return ret;
	have_assign = !ret;

	if (!have_mon && !have_assign)
		ksft_print_msg("No node scoped monitoring, only the schema is checked\n");

	for (nid = 0; nid < MAX_NODES; nid++) {
		if (!cpuless.has[nid])
			continue;

		in_mon = have_mon && mon.has[nid];
		in_assign = have_assign && assign.has[nid];
		if (!ctrl.has[nid] && !in_mon && !in_assign)
			continue;

		ksft_print_msg("CPU-less node %u: schema %s, mon_data %s, assignments %s\n",
			       nid, view_state(true, ctrl.has[nid]),
			       view_state(have_mon, in_mon),
			       view_state(have_assign, in_assign));

		if (!ctrl.has[nid] || (have_mon && !in_mon) ||
		    (have_assign && !in_assign)) {
			ksft_print_msg("CPU-less node %u is not listed consistently\n", nid);
			fail++;
		}
	}

	return fail ? 1 : 0;
}

struct resctrl_test cpuless_domain_test = {
	.name = "CPULESS_DOMAIN",
	.group = "CPULESS",
	.resource = "MB",
	.feature_check = cpuless_feature_check,
	.run_test = cpuless_domain_run_test,
};

/* Read the memory bandwidth of a node from the schemata of the test group. */
static int read_node_bw(unsigned int nid, unsigned long *bw)
{
	char val[32], *end;
	int ret;

	ret = get_numa_domain_val(CPULESS_GRP_SCHEMATA, MB_NODE_SCHEMA, nid,
				  val, sizeof(val));
	if (ret)
		return ret;

	errno = 0;
	*bw = strtoul(val, &end, 10);
	if (errno || end == val || *end != '\0')
		return -EINVAL;

	return 0;
}

/* Write the memory bandwidth of a node to the schemata of the test group. */
static int write_node_bw(unsigned int nid, unsigned long bw)
{
	char schema[64];
	int ret = 0;
	int fd, len;

	len = snprintf(schema, sizeof(schema), "%s:%u=%lu\n", MB_NODE_SCHEMA, nid, bw);

	fd = open(CPULESS_GRP_SCHEMATA, O_WRONLY);
	if (fd < 0)
		return -errno;

	if (write(fd, schema, len) < 0)
		ret = -errno;
	close(fd);

	return ret;
}

/*
 * Write a memory bandwidth to one CPU-less node and check that it changed
 * the bandwidth of that node and of no other domain. Reading the bandwidth
 * back is only the means to observe that.
 */
static int cpuless_node_isolated(unsigned int nid, const struct node_set *ctrl,
				 const unsigned long *init_bw)
{
	unsigned long bw, expected;
	unsigned int id;
	int fail = 0;
	int ret;

	ret = write_node_bw(nid, CPULESS_TEST_BW);
	if (ret) {
		ksft_print_msg("Failed to write CPU-less node %u: %s\n", nid, strerror(-ret));
		return ret;
	}

	for (id = 0; id < MAX_NODES; id++) {
		if (!ctrl->has[id])
			continue;

		ret = read_node_bw(id, &bw);
		if (ret) {
			ksft_print_msg("Failed to read node %u: %s\n", id, strerror(-ret));
			fail++;
			continue;
		}

		expected = id == nid ? CPULESS_TEST_BW : init_bw[id];
		if (bw != expected) {
			ksft_print_msg("Write to CPU-less node %u: node %u is %lu, expected %lu\n",
				       nid, id, bw, expected);
			fail++;
		}
	}

	ret = write_node_bw(nid, init_bw[nid]);
	if (ret) {
		ksft_print_msg("Failed to restore CPU-less node %u: %s\n", nid, strerror(-ret));
		return ret;
	}

	ksft_print_msg("%s Check write to CPU-less node %u changes no other domain\n",
		       fail ? "Fail:" : "Pass:", nid);

	return fail ? 1 : 0;
}

/*
 * A CPU-less node without a domain has no hardware to apply a memory
 * bandwidth to, so a write to it must be rejected.
 */
static int cpuless_node_rejected(unsigned int nid)
{
	int ret;

	ret = write_node_bw(nid, CPULESS_TEST_BW);
	if (ret != -EINVAL) {
		ksft_print_msg("Fail: Check CPU-less node %u without a domain rejects a write\n",
			       nid);
		ksft_print_msg("Expected EINVAL, got %s\n", ret ? strerror(-ret) : "success");
		return 1;
	}

	ksft_print_msg("Pass: Check CPU-less node %u without a domain rejects a write\n", nid);

	return 0;
}

/*
 * All CPU-less nodes borrow the same CPUs, so their domains cannot be told
 * apart by CPU. Each of them must still have its own memory bandwidth: a
 * write to one CPU-less node must not change any other domain.
 *
 * Which CPU-less nodes have a domain is a property of the hardware. A
 * CPU-less node without a domain must not accept a memory bandwidth.
 */
static int cpuless_schemata_run_test(const struct resctrl_test *test,
				     const struct user_params *uparams)
{
	struct node_set cpuless, ctrl;
	unsigned long *init_bw;
	unsigned int nid;
	int fail = 0;
	int ret;

	ret = get_cpuless_nodes(&cpuless);
	if (ret)
		return ret;

	init_bw = calloc(MAX_NODES, sizeof(*init_bw));
	if (!init_bw)
		return -ENOMEM;

	if (mkdir(CPULESS_GRP_PATH, 0755)) {
		ret = -errno;
		ksft_print_msg("Failed to create the test group: %s\n", strerror(-ret));
		goto out_free;
	}

	ret = get_numa_domain_ids(CPULESS_GRP_SCHEMATA, MB_NODE_SCHEMA, &ctrl);
	if (ret)
		goto out_rmdir;

	for (nid = 0; nid < MAX_NODES; nid++) {
		if (!ctrl.has[nid])
			continue;

		ret = read_node_bw(nid, &init_bw[nid]);
		if (ret)
			goto out_rmdir;
	}

	for (nid = 0; nid < MAX_NODES; nid++) {
		if (!cpuless.has[nid])
			continue;

		if (ctrl.has[nid])
			ret = cpuless_node_isolated(nid, &ctrl, init_bw);
		else
			ret = cpuless_node_rejected(nid);
		if (ret)
			fail++;
	}

	ret = fail ? 1 : 0;

out_rmdir:
	rmdir(CPULESS_GRP_PATH);
out_free:
	free(init_bw);

	return ret;
}

struct resctrl_test cpuless_schemata_test = {
	.name = "CPULESS_SCHEMATA",
	.group = "CPULESS",
	.resource = "MB",
	.feature_check = cpuless_feature_check,
	.run_test = cpuless_schemata_run_test,
};

/* Read the counter assignment state of a node, 'e' or '_', in the test group. */
static int read_node_assign(unsigned int nid, char *state)
{
	char val[8];
	int ret;

	ret = get_numa_domain_val(CPULESS_GRP_ASSIGN, MBM_NODE_EVENT, nid, val, sizeof(val));
	if (ret)
		return ret;

	if (strcmp(val, "e") && strcmp(val, "_"))
		return -EINVAL;

	*state = val[0];

	return 0;
}

/* Write the counter assignment state of a node, 'e' or '_', in the test group. */
static int write_node_assign(unsigned int nid, char state)
{
	char assign[64];
	int ret = 0;
	int fd, len;

	len = snprintf(assign, sizeof(assign), "%s:%u=%c\n", MBM_NODE_EVENT, nid, state);

	fd = open(CPULESS_GRP_ASSIGN, O_WRONLY);
	if (fd < 0)
		return -errno;

	if (write(fd, assign, len) < 0)
		ret = -errno;
	close(fd);

	return ret;
}

/* Read what the counter of a node reports in the test group. */
static int read_node_cntr(unsigned int nid, char *val, size_t len)
{
	char path[256];
	int ret = 0;
	FILE *fp;

	snprintf(path, sizeof(path), "%s/%s%02u/%s", CPULESS_GRP_MON_DATA,
		 MON_NODE_PREFIX, nid, MBM_NODE_EVENT);

	fp = fopen(path, "r");
	if (!fp)
		return -errno;

	if (!fgets(val, len, fp))
		ret = -EIO;
	else
		val[strcspn(val, "\n")] = '\0';
	fclose(fp);

	return ret;
}

/*
 * Check every domain of the test group after the counter assignment state of
 * @nid was set to @state. Only @nid may have changed. The counter of each
 * domain must report what the state of that domain says: "Unassigned" when
 * it is not assigned, and never "Unassigned" when it is. "Error" means the
 * counter could not be read on a CPU of its domain.
 *
 * Return: Number of failed checks.
 */
static int check_node_assign(unsigned int nid, char state, const struct node_set *mon,
			     const char *init_state)
{
	char expected, cur, val[32];
	unsigned int id;
	int fail = 0;
	int ret;

	for (id = 0; id < MAX_NODES; id++) {
		if (!mon->has[id])
			continue;

		expected = id == nid ? state : init_state[id];

		ret = read_node_assign(id, &cur);
		if (ret) {
			ksft_print_msg("Failed to read the state of node %u: %s\n",
				       id, strerror(-ret));
			fail++;
			continue;
		}

		if (cur != expected) {
			ksft_print_msg("CPU-less node %u set to '%c': node %u is '%c', not '%c'\n",
				       nid, state, id, cur, expected);
			fail++;
			continue;
		}

		ret = read_node_cntr(id, val, sizeof(val));
		if (ret) {
			ksft_print_msg("Failed to read the counter of node %u: %s\n",
				       id, strerror(-ret));
			fail++;
			continue;
		}

		if ((expected == '_') != !strcmp(val, "Unassigned") || !strcmp(val, "Error")) {
			ksft_print_msg("CPU-less node %u set to '%c': node %u is '%c', reads %s\n",
				       nid, state, id, cur, val);
			fail++;
		}
	}

	return fail;
}

/*
 * Flip the counter assignment state of one CPU-less node and flip it back.
 * Check after each step that it changed that node and no other domain.
 */
static int cpuless_node_assign(unsigned int nid, const struct node_set *mon,
			       const char *init_state)
{
	char state = init_state[nid] == 'e' ? '_' : 'e';
	int fail = 0;
	int ret;

	ret = write_node_assign(nid, state);
	if (ret) {
		ksft_print_msg("Failed to set CPU-less node %u to '%c': %s\n",
			       nid, state, strerror(-ret));
		return ret;
	}

	fail += check_node_assign(nid, state, mon, init_state);

	ret = write_node_assign(nid, init_state[nid]);
	if (ret) {
		ksft_print_msg("Failed to restore CPU-less node %u: %s\n", nid, strerror(-ret));
		return ret;
	}

	fail += check_node_assign(nid, init_state[nid], mon, init_state);

	ksft_print_msg("%s Check counter assignment of CPU-less node %u changes no other domain\n",
		       fail ? "Fail:" : "Pass:", nid);

	return fail ? 1 : 0;
}

/*
 * A CPU-less node without a domain has no counter to assign, so assigning one
 * must be rejected.
 */
static int cpuless_node_assign_rejected(unsigned int nid)
{
	int ret;

	ret = write_node_assign(nid, 'e');
	if (ret != -EINVAL) {
		ksft_print_msg("Fail: Check CPU-less node %u without a domain rejects a counter\n",
			       nid);
		ksft_print_msg("Expected EINVAL, got %s\n", ret ? strerror(-ret) : "success");
		return 1;
	}

	ksft_print_msg("Pass: Check CPU-less node %u without a domain rejects a counter\n", nid);

	return 0;
}

static bool cpuless_assign_feature_check(const struct resctrl_test *test)
{
	struct node_set mon;

	if (!cpuless_feature_check(test))
		return false;

	if (get_numa_domain_ids(MBM_NODE_ASSIGN_PATH, MBM_NODE_EVENT, &mon)) {
		ksft_print_msg("No assignable counters for node scoped monitoring\n");
		return false;
	}

	return true;
}

/*
 * Counters are assigned per domain. All CPU-less nodes borrow the same CPUs,
 * so their domains cannot be told apart by CPU: assigning or unassigning the
 * counter of one CPU-less node must not change any other domain, and an
 * assigned counter must be readable through the borrowed CPUs.
 *
 * A CPU-less node without a domain must not accept a counter.
 */
static int cpuless_assign_run_test(const struct resctrl_test *test,
				   const struct user_params *uparams)
{
	struct node_set cpuless, mon;
	char *init_state;
	unsigned int nid;
	int fail = 0;
	int ret;

	ret = get_cpuless_nodes(&cpuless);
	if (ret)
		return ret;

	init_state = calloc(MAX_NODES, sizeof(*init_state));
	if (!init_state)
		return -ENOMEM;

	if (mkdir(CPULESS_GRP_PATH, 0755)) {
		ret = -errno;
		ksft_print_msg("Failed to create the test group: %s\n", strerror(-ret));
		goto out_free;
	}

	ret = get_numa_domain_ids(CPULESS_GRP_ASSIGN, MBM_NODE_EVENT, &mon);
	if (ret)
		goto out_rmdir;

	for (nid = 0; nid < MAX_NODES; nid++) {
		if (!mon.has[nid])
			continue;

		ret = read_node_assign(nid, &init_state[nid]);
		if (ret)
			goto out_rmdir;
	}

	for (nid = 0; nid < MAX_NODES; nid++) {
		if (!cpuless.has[nid])
			continue;

		if (mon.has[nid])
			ret = cpuless_node_assign(nid, &mon, init_state);
		else
			ret = cpuless_node_assign_rejected(nid);
		if (ret)
			fail++;
	}

	ret = fail ? 1 : 0;

out_rmdir:
	rmdir(CPULESS_GRP_PATH);
out_free:
	free(init_state);

	return ret;
}

struct resctrl_test cpuless_assign_test = {
	.name = "CPULESS_ASSIGN",
	.group = "CPULESS",
	.resource = "MB",
	.feature_check = cpuless_assign_feature_check,
	.run_test = cpuless_assign_run_test,
};
