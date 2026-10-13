// SPDX-License-Identifier: GPL-2.0
/*
 * Memory bandwidth monitoring and allocation library
 *
 * Copyright (C) 2018 Intel Corporation
 *
 * Authors:
 *    Sai Praneeth Prakhya <sai.praneeth.prakhya@intel.com>,
 *    Fenghua Yu <fenghua.yu@intel.com>
 */
#include "resctrl.h"

#define DYN_PMU_PATH		"/sys/bus/event_source/devices"
#define MAX_TOKENS		5

#define CON_MBM_BYTES_PATH		\
	"%s/%s/mon_data/mon_L3_%02d/%s"

struct membw_read_format {
	__u64 value;         /* The value of the event */
	__u64 time_enabled;  /* if PERF_FORMAT_TOTAL_TIME_ENABLED */
	__u64 time_running;  /* if PERF_FORMAT_TOTAL_TIME_RUNNING */
	__u64 id;            /* if PERF_FORMAT_ID */
};

/*
 * struct mem_bw_pmu - perf PMU usable as reference for memory read bandwidth
 * @name:		Name of the PMU under DYN_PMU_PATH without the trailing
 *			instance number, for example "uncore_imc_" matches the
 *			"uncore_imc_<n>" instances.
 * @event:		Name of the memory read event in the "events" directory
 *			of each instance. The event file is expected to contain
 *			"event=" and optionally "umask=" terms.
 * @bytes_per_count:	Number of bytes transferred per increment of @event.
 */
struct mem_bw_pmu {
	const char *name;
	const char *event;
	unsigned int bytes_per_count;
};

/*
 * PMUs that can provide a memory read bandwidth reference against which the
 * bandwidth reported by resctrl is validated, in order of preference. The
 * first PMU with at least one instance present in DYN_PMU_PATH is used.
 */
static const struct mem_bw_pmu mem_bw_pmus[] = {
	/* Intel integrated memory controller, one CAS read per 64 byte line. */
	{ "uncore_imc_", "cas_count_read", 64 },
	/* NVIDIA unified coherence fabric, counts bytes read. */
	{ "nvidia_ucf_pmu_", "mem_bytes_rd", 1 },
};

struct mem_bw_counter {
	struct list_head entry;
	__u32 type;
	__u64 event;
	__u64 umask;
	struct perf_event_attr pe;
	int fd;
};

static char mbm_path[1024];
static LIST_HEAD(mem_bw_counters);
static const struct mem_bw_pmu *mem_bw_pmu;
static const struct resctrl_test *current_test;

static void read_mem_bw_initialize_perf_event_attr(struct mem_bw_counter *counter)
{
	memset(&counter->pe, 0, sizeof(struct perf_event_attr));
	counter->pe.type = counter->type;
	counter->pe.size = sizeof(struct perf_event_attr);
	counter->pe.disabled = 1;
	counter->pe.inherit = 1;
	counter->pe.exclude_guest = 0;
	counter->pe.config = counter->umask << 8 | counter->event;
	counter->pe.sample_type = PERF_SAMPLE_IDENTIFIER;
	counter->pe.read_format =
		PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING;
}

static void read_mem_bw_ioctl_perf_event_ioc_reset_enable(struct mem_bw_counter *counter)
{
	ioctl(counter->fd, PERF_EVENT_IOC_RESET, 0);
	ioctl(counter->fd, PERF_EVENT_IOC_ENABLE, 0);
}

static void read_mem_bw_ioctl_perf_event_ioc_disable(struct mem_bw_counter *counter)
{
	ioctl(counter->fd, PERF_EVENT_IOC_DISABLE, 0);
}

/*
 * get_read_event_and_umask:	Parse config into event and umask
 * @event_cfg:	Contents of the event file ("event=0x4,umask=0x3")
 * @counter:	Memory bandwidth counter to fill in
 */
static void get_read_event_and_umask(char *event_cfg, struct mem_bw_counter *counter)
{
	char *token[MAX_TOKENS];
	int i = 0;

	token[0] = strtok(event_cfg, "=,");

	for (i = 1; i < MAX_TOKENS; i++)
		token[i] = strtok(NULL, "=,");

	for (i = 0; i < MAX_TOKENS - 1; i++) {
		if (!token[i])
			break;
		if (strcmp(token[i], "event") == 0)
			counter->event = strtol(token[i + 1], NULL, 16);
		if (strcmp(token[i], "umask") == 0)
			counter->umask = strtol(token[i + 1], NULL, 16);
	}
}

static int open_perf_read_event(int cpu_no, struct mem_bw_counter *counter)
{
	counter->fd = perf_event_open(&counter->pe, -1, cpu_no, -1,
				      PERF_FLAG_FD_CLOEXEC);

	if (counter->fd == -1) {
		fprintf(stderr, "Error opening leader %llx\n",
			counter->pe.config);

		return -1;
	}

	return 0;
}

/*
 * mem_bw_pmu_instance - Check if a PMU directory is an instance of @pmu
 * @pmu:	Reference PMU description
 * @name:	Name of a directory in DYN_PMU_PATH
 *
 * Instances are named "<pmu->name><n>". Directories that only share the
 * prefix, such as "uncore_imc_free_running", are not instances.
 *
 * Return: True if @name is an instance of @pmu, else false.
 */
static bool mem_bw_pmu_instance(const struct mem_bw_pmu *pmu, const char *name)
{
	size_t len = strlen(pmu->name);

	return !strncmp(name, pmu->name, len) && isdigit(name[len]);
}

/*
 * add_mem_bw_counter - Create a counter for the read event of a PMU instance
 * @pmu_dir:	Directory of the PMU instance in DYN_PMU_PATH
 *
 * Read the perf type of the PMU instance and the config of its memory read
 * event and add a counter to mem_bw_counters.
 *
 * Return: 0 on success, < 0 on failure.
 */
static int add_mem_bw_counter(const char *pmu_dir)
{
	struct mem_bw_counter *counter;
	char path[PATH_MAX];
	char event_cfg[1024];
	unsigned int type;
	int path_len;
	FILE *fp;
	int ret;

	path_len = snprintf(path, sizeof(path), "%s/type", pmu_dir);
	if (path_len >= sizeof(path)) {
		ksft_print_msg("Unable to create path to %s/type\n", pmu_dir);
		return -1;
	}
	fp = fopen(path, "r");
	if (!fp) {
		ksft_perror("Failed to open PMU type file");
		return -1;
	}
	ret = fscanf(fp, "%u", &type);
	fclose(fp);
	if (ret <= 0) {
		ksft_perror("Could not get PMU type");
		return -1;
	}

	path_len = snprintf(path, sizeof(path), "%s/events/%s", pmu_dir,
			    mem_bw_pmu->event);
	if (path_len >= sizeof(path)) {
		ksft_print_msg("Unable to create path to %s/events/%s\n",
			       pmu_dir, mem_bw_pmu->event);
		return -1;
	}
	fp = fopen(path, "r");
	if (!fp) {
		ksft_perror("Failed to open PMU event file");
		return -1;
	}
	ret = fscanf(fp, "%1023s", event_cfg);
	fclose(fp);
	if (ret <= 0) {
		ksft_perror("Could not get PMU event config");
		return -1;
	}

	counter = calloc(1, sizeof(*counter));
	if (!counter) {
		ksft_perror("Unable to allocate memory bandwidth counter");
		return -1;
	}

	counter->type = type;
	get_read_event_and_umask(event_cfg, counter);
	list_add(&counter->entry, &mem_bw_counters);

	return 0;
}

/*
 * enumerate_mem_bw_counters - Discover the reference PMU and its instances
 *
 * Select the first PMU in mem_bw_pmus[] that has an instance present in
 * DYN_PMU_PATH and create a counter for the memory read event of each of
 * its instances.
 *
 * Return: 0 on success, < 0 on failure or if no reference PMU is present.
 */
static int enumerate_mem_bw_counters(void)
{
	char pmu_dir[PATH_MAX];
	struct dirent *ep;
	int path_len;
	int ret;
	DIR *dp;
	int i;

	for (i = 0; i < ARRAY_SIZE(mem_bw_pmus); i++) {
		mem_bw_pmu = &mem_bw_pmus[i];

		dp = opendir(DYN_PMU_PATH);
		if (!dp) {
			ksft_perror("Unable to open PMU directory");
			goto err;
		}

		while ((ep = readdir(dp))) {
			if (!mem_bw_pmu_instance(mem_bw_pmu, ep->d_name))
				continue;

			path_len = snprintf(pmu_dir, sizeof(pmu_dir), "%s/%s",
					    DYN_PMU_PATH, ep->d_name);
			if (path_len >= sizeof(pmu_dir)) {
				ksft_print_msg("Unable to create path to %s/%s\n",
					       DYN_PMU_PATH, ep->d_name);
				closedir(dp);
				goto err;
			}

			ret = add_mem_bw_counter(pmu_dir);
			if (ret) {
				closedir(dp);
				goto err;
			}
		}
		closedir(dp);

		if (!list_empty(&mem_bw_counters))
			return 0;
	}

	ksft_print_msg("Unable to find a reference memory bandwidth PMU\n");
err:
	cleanup_read_mem_bw_ref();
	mem_bw_pmu = NULL;

	return -1;
}

/*
 * mem_bw_ref_pmu_exists - Check if a reference memory bandwidth PMU is present
 *
 * The MBM and MBA tests validate the memory bandwidth reported by resctrl
 * against one of the PMUs in mem_bw_pmus[] and cannot run without one.
 *
 * Return: True if an instance of a reference PMU is present, else false.
 */
bool mem_bw_ref_pmu_exists(void)
{
	bool found = false;
	struct dirent *ep;
	DIR *dp;
	int i;

	dp = opendir(DYN_PMU_PATH);
	if (!dp)
		return false;

	while (!found && (ep = readdir(dp))) {
		for (i = 0; i < ARRAY_SIZE(mem_bw_pmus); i++) {
			if (mem_bw_pmu_instance(&mem_bw_pmus[i], ep->d_name)) {
				found = true;
				break;
			}
		}
	}
	closedir(dp);

	if (!found)
		ksft_print_msg("No reference memory bandwidth PMU found\n");

	return found;
}

int initialize_read_mem_bw_ref(void)
{
	struct mem_bw_counter *counter;
	int ret;

	ret = enumerate_mem_bw_counters();
	if (ret < 0)
		return ret;

	/* Initialize perf_event_attr structures for all counters. */
	list_for_each_entry(counter, &mem_bw_counters, entry)
		read_mem_bw_initialize_perf_event_attr(counter);

	return 0;
}

void cleanup_read_mem_bw_ref(void)
{
	struct mem_bw_counter *counter, *tmp;

	list_for_each_entry_safe(counter, tmp, &mem_bw_counters, entry) {
		list_del(&counter->entry);
		free(counter);
	}
}

static void perf_close_ref_read_mem_bw(void)
{
	struct mem_bw_counter *counter;

	list_for_each_entry(counter, &mem_bw_counters, entry) {
		if (counter->fd != -1)
			close(counter->fd);
	}
}

/*
 * perf_open_ref_read_mem_bw - Open perf fds for the reference counters
 * @cpu_no: CPU number that the benchmark PID is bound to
 *
 * Return: = 0 on success. < 0 on failure.
 */
static int perf_open_ref_read_mem_bw(int cpu_no)
{
	struct mem_bw_counter *counter;
	int ret;

	list_for_each_entry(counter, &mem_bw_counters, entry)
		counter->fd = -1;

	list_for_each_entry(counter, &mem_bw_counters, entry) {
		ret = open_perf_read_event(cpu_no, counter);
		if (ret)
			goto close_fds;
	}

	return 0;

close_fds:
	perf_close_ref_read_mem_bw();
	return -1;
}

/*
 * do_ref_read_mem_bw_test - Perform memory bandwidth test
 *
 * Runs memory bandwidth test over one second period. Also, handles starting
 * and stopping of the reference perf counters around the test.
 */
static void do_ref_read_mem_bw_test(void)
{
	struct mem_bw_counter *counter;

	list_for_each_entry(counter, &mem_bw_counters, entry)
		read_mem_bw_ioctl_perf_event_ioc_reset_enable(counter);

	sleep(1);

	/* Stop counters after a second to get results. */
	list_for_each_entry(counter, &mem_bw_counters, entry)
		read_mem_bw_ioctl_perf_event_ioc_disable(counter);
}

/*
 * get_read_mem_bw_ref - Memory read bandwidth as reported by the reference PMU
 * @bw_ref:	Memory read bandwidth in MB
 *
 * Memory read bandwidth utilized by a process on a socket can be calculated
 * using the memory read events of all instances of the reference PMU. Perf
 * events are used to read these counters.
 *
 * Return: = 0 on success. < 0 on failure.
 */
static int get_read_mem_bw_ref(float *bw_ref)
{
	float reads = 0, of_mul_read = 1;
	struct mem_bw_counter *r;

	/*
	 * Log read event values from all reference counters.
	 * Take overflow into consideration before calculating total bandwidth.
	 */
	list_for_each_entry(r, &mem_bw_counters, entry) {
		struct membw_read_format measurement;

		if (read(r->fd, &measurement, sizeof(measurement)) == -1) {
			ksft_perror("Couldn't get read bandwidth through reference PMU");
			return -1;
		}

		__u64 r_time_enabled = measurement.time_enabled;
		__u64 r_time_running = measurement.time_running;

		if (r_time_enabled != r_time_running)
			of_mul_read = (float)r_time_enabled /
					(float)r_time_running;

		reads += (double)measurement.value * of_mul_read *
			 mem_bw_pmu->bytes_per_count / MB;
	}

	*bw_ref = reads;
	return 0;
}

/*
 * initialize_mem_bw_resctrl:	Populate the path for the selected MBM event
 * @param:	Parameters passed to resctrl_val()
 * @domain_id:	Domain ID (cache ID; for MB, L3 cache ID)
 * @mbm_event:	Name of the MBM event file
 */
void initialize_mem_bw_resctrl(const struct resctrl_val_param *param,
			       int domain_id, const char *mbm_event)
{
	sprintf(mbm_path, CON_MBM_BYTES_PATH, RESCTRL_PATH,
		param->ctrlgrp, domain_id, mbm_event);
}

/*
 * Open file to read MBM bytes from resctrl FS
 */
static FILE *open_mem_bw_resctrl(const char *mbm_bw_file)
{
	FILE *fp;

	fp = fopen(mbm_bw_file, "r");
	if (!fp)
		ksft_perror("Failed to open memory bandwidth file");

	return fp;
}

/*
 * Get MBM bytes as reported by resctrl FS
 */
static int get_mem_bw_resctrl(FILE *fp, unsigned long *mbm_bytes)
{
	if (fscanf(fp, "%lu\n", mbm_bytes) <= 0) {
		ksft_perror("Could not get MBM bytes");
		return -1;
	}
	return 0;
}

static pid_t bm_pid;

void ctrlc_handler(int signum, siginfo_t *info, void *ptr)
{
	/* Only kill child after bm_pid is set after fork() */
	if (bm_pid)
		kill(bm_pid, SIGKILL);
	umount_resctrlfs();
	if (current_test && current_test->cleanup)
		current_test->cleanup();
	ksft_print_msg("Ending\n\n");

	exit(EXIT_SUCCESS);
}

/*
 * Register CTRL-C handler for parent, as it has to kill
 * child process before exiting.
 */
int signal_handler_register(const struct resctrl_test *test)
{
	struct sigaction sigact = {};
	int ret = 0;

	bm_pid = 0;

	current_test = test;
	sigact.sa_sigaction = ctrlc_handler;
	sigemptyset(&sigact.sa_mask);
	sigact.sa_flags = SA_SIGINFO;
	if (sigaction(SIGINT, &sigact, NULL) ||
	    sigaction(SIGTERM, &sigact, NULL) ||
	    sigaction(SIGHUP, &sigact, NULL)) {
		ksft_perror("sigaction");
		ret = -1;
	}
	return ret;
}

/*
 * Reset signal handler to SIG_DFL.
 * Non-Value return because the caller should keep
 * the error code of other path even if sigaction fails.
 */
void signal_handler_unregister(void)
{
	struct sigaction sigact = {};

	current_test = NULL;
	sigact.sa_handler = SIG_DFL;
	sigemptyset(&sigact.sa_mask);
	if (sigaction(SIGINT, &sigact, NULL) ||
	    sigaction(SIGTERM, &sigact, NULL) ||
	    sigaction(SIGHUP, &sigact, NULL)) {
		ksft_perror("sigaction");
	}
}

/*
 * print_results_bw:	the memory bandwidth results are stored in a file
 * @filename:		file that stores the results
 * @bm_pid:		child pid that runs benchmark
 * @bw_imc:		perf imc counter value
 * @bw_resc:		memory bandwidth value
 *
 * Return:		0 on success, < 0 on error.
 */
static int print_results_bw(char *filename, pid_t bm_pid, float bw_imc,
			    unsigned long bw_resc)
{
	unsigned long diff = fabs(bw_imc - bw_resc);
	FILE *fp;

	if (strcmp(filename, "stdio") == 0 || strcmp(filename, "stderr") == 0) {
		printf("Pid: %d \t Mem_BW_iMC: %f \t ", (int)bm_pid, bw_imc);
		printf("Mem_BW_resc: %lu \t Difference: %lu\n", bw_resc, diff);
	} else {
		fp = fopen(filename, "a");
		if (!fp) {
			ksft_perror("Cannot open results file");

			return -1;
		}
		if (fprintf(fp, "Pid: %d \t Mem_BW_iMC: %f \t Mem_BW_resc: %lu \t Difference: %lu\n",
			    (int)bm_pid, bw_imc, bw_resc, diff) <= 0) {
			ksft_print_msg("Could not log results\n");
			fclose(fp);

			return -1;
		}
		fclose(fp);
	}

	return 0;
}

/*
 * measure_read_mem_bw - Measures read memory bandwidth numbers while benchmark runs
 * @uparams:		User supplied parameters
 * @param:		Parameters passed to resctrl_val()
 * @bm_pid:		PID that runs the benchmark
 *
 * Measure memory bandwidth from resctrl and from the reference PMU and
 * compare the two values to validate the resctrl value. It takes 1 sec
 * to measure the data.
 * resctrl does not distinguish between read and write operations so
 * its data includes all memory operations.
 */
int measure_read_mem_bw(const struct user_params *uparams,
			struct resctrl_val_param *param, pid_t bm_pid)
{
	unsigned long bw_resc, bw_resc_start, bw_resc_end;
	FILE *mem_bw_fp;
	float bw_imc;
	int ret;

	mem_bw_fp = open_mem_bw_resctrl(mbm_path);
	if (!mem_bw_fp)
		return -1;

	ret = perf_open_ref_read_mem_bw(uparams->cpu);
	if (ret < 0)
		goto close_fp;

	ret = get_mem_bw_resctrl(mem_bw_fp, &bw_resc_start);
	if (ret < 0)
		goto close_ref;

	rewind(mem_bw_fp);

	do_ref_read_mem_bw_test();

	ret = get_mem_bw_resctrl(mem_bw_fp, &bw_resc_end);
	if (ret < 0)
		goto close_ref;

	ret = get_read_mem_bw_ref(&bw_imc);
	if (ret < 0)
		goto close_ref;

	perf_close_ref_read_mem_bw();
	fclose(mem_bw_fp);

	bw_resc = (bw_resc_end - bw_resc_start) / MB;

	return print_results_bw(param->filename, bm_pid, bw_imc, bw_resc);

close_ref:
	perf_close_ref_read_mem_bw();
close_fp:
	fclose(mem_bw_fp);
	return ret;
}

/*
 * resctrl_val:	execute benchmark and measure memory bandwidth on
 *			the benchmark
 * @test:		test information structure
 * @uparams:		user supplied parameters
 * @param:		parameters passed to resctrl_val()
 *
 * Return:		0 when the test was run, < 0 on error.
 */
int resctrl_val(const struct resctrl_test *test,
		const struct user_params *uparams,
		struct resctrl_val_param *param)
{
	unsigned char *buf = NULL;
	cpu_set_t old_affinity;
	int domain_id;
	int ret = 0;
	pid_t ppid;

	if (strcmp(param->filename, "") == 0)
		sprintf(param->filename, "stdio");

	ret = get_domain_id(test->resource, uparams->cpu, &domain_id);
	if (ret < 0) {
		ksft_print_msg("Could not get domain ID\n");
		return ret;
	}

	ppid = getpid();

	/* Taskset test to specified CPU. */
	ret = taskset_benchmark(ppid, uparams->cpu, &old_affinity);
	if (ret)
		return ret;

	/* Write test to specified control & monitoring group in resctrl FS. */
	ret = write_bm_pid_to_resctrl(ppid, param->ctrlgrp, param->mongrp);
	if (ret)
		goto reset_affinity;

	if (param->init) {
		ret = param->init(test, uparams, param, domain_id);
		if (ret)
			goto reset_affinity;
	}

	/*
	 * If not running user provided benchmark, run the default
	 * "fill_buf". First phase of "fill_buf" is to prepare the
	 * buffer that the benchmark will operate on. No measurements
	 * are needed during this phase and prepared memory will be
	 * passed to next part of benchmark via copy-on-write thus
	 * no impact on the benchmark that relies on reading from
	 * memory only.
	 */
	if (param->fill_buf) {
		buf = alloc_buffer(param->fill_buf->buf_size,
				   param->fill_buf->memflush);
		if (!buf) {
			ret = -ENOMEM;
			goto reset_affinity;
		}
	}

	fflush(stdout);
	bm_pid = fork();
	if (bm_pid == -1) {
		ret = -errno;
		ksft_perror("Unable to fork");
		goto free_buf;
	}

	/*
	 * What needs to be measured runs in separate process until
	 * terminated.
	 */
	if (bm_pid == 0) {
		if (param->fill_buf)
			fill_cache_read(buf, param->fill_buf->buf_size, false);
		else if (uparams->benchmark_cmd[0])
			execvp(uparams->benchmark_cmd[0], (char **)uparams->benchmark_cmd);
		exit(EXIT_SUCCESS);
	}

	ksft_print_msg("Benchmark PID: %d\n", (int)bm_pid);

	/* Give benchmark enough time to fully run. */
	sleep(1);

	/* Test runs until the callback setup() tells the test to stop. */
	while (1) {
		ret = param->setup(test, uparams, param);
		if (ret == END_OF_TESTS) {
			ret = 0;
			break;
		}
		if (ret < 0)
			break;

		ret = param->measure(uparams, param, bm_pid);
		if (ret)
			break;
	}

	kill(bm_pid, SIGKILL);
free_buf:
	free(buf);
reset_affinity:
	taskset_restore(ppid, &old_affinity);
	return ret;
}
