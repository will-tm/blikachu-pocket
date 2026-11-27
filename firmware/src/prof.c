/*
 * Sampling profiler: a 2 kHz kernel timer records the interrupted PC
 * into a PSRAM ring. The RISC-V ISR entry saves the interrupted stack
 * pointer, which addresses the exception frame, at the top of the
 * interrupt stack.
 * `prof start`, `prof stop`, `prof dump` prints the samples as hex for
 * host-side symbolization.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/kernel_structs.h>
#include <zephyr/shell/shell.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

#define PROF_SAMPLES 8192U

static uint32_t *prof_pc;
static uint32_t prof_count;

static void prof_tick(struct k_timer *timer)
{
	ARG_UNUSED(timer);
	if (prof_count < PROF_SAMPLES) {
		const struct arch_esf *esf =
			*(const struct arch_esf **)(_kernel.cpus[0].irq_stack - 16);

		prof_pc[prof_count++] = esf->mepc;
	}
}
static K_TIMER_DEFINE(prof_timer, prof_tick, NULL);

static int cmd_prof_start(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	k_timer_stop(&prof_timer);
	if (!prof_pc) {
		prof_pc = malloc(PROF_SAMPLES * sizeof(*prof_pc));
		if (!prof_pc) return -ENOMEM;
	}
	prof_count = 0;
	k_timer_start(&prof_timer, K_USEC(500), K_USEC(500));
	shell_print(sh, "profiling at 2 kHz, up to %u samples", PROF_SAMPLES);
	return 0;
}

static int cmd_prof_stop(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	k_timer_stop(&prof_timer);
	shell_print(sh, "%u samples", prof_count);
	return 0;
}

static int cmd_prof_dump(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	k_timer_stop(&prof_timer);
	for (uint32_t i = 0; i < prof_count; i += 8) {
		char line[80];
		size_t used = 1;
		line[0] = 'P';
		for (uint32_t j = i; j < MIN(i + 8, prof_count); ++j) {
			used += snprintf(line + used, sizeof(line) - used, " %08x", prof_pc[j]);
		}
		shell_print(sh, "%s", line);
	}
	shell_print(sh, "END %u", prof_count);
	free(prof_pc);
	prof_pc = NULL;
	prof_count = 0;
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_prof,
	SHELL_CMD(start, NULL, "start PC sampling", cmd_prof_start),
	SHELL_CMD(stop, NULL, "stop PC sampling", cmd_prof_stop),
	SHELL_CMD(dump, NULL, "print samples", cmd_prof_dump),
	SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(prof, &sub_prof, "Sampling PC profiler", NULL);
