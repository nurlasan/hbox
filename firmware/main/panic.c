#include "panic.h"

#include <stdio.h>
#include <string.h>
#include <esp_attr.h>
#include <esp_cpu_utils.h>
#include <esp_debug_helpers.h>
#include <esp_memory_utils.h>
#include <esp_private/panic_internal.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <xtensa_context.h>

#define MAGIC 0x48425050 /* "HBPP" */
#define DEPTH 8

static RTC_NOINIT_ATTR struct {
	uint32_t magic;
	uint32_t exception;
	uint32_t pc[DEPTH];
	uint32_t n;
	char task[12];
} saved;

static char last[16 + 12 + DEPTH * 11];

/* esp_panic_handler с ключом линковщика --wrap: сначала запомнить, потом обычная обработка */
void __real_esp_panic_handler(panic_info_t *info);

void IRAM_ATTR __wrap_esp_panic_handler(panic_info_t *info)
{
	const XtExcFrame *f = info->frame;

	saved.magic = 0;
	saved.exception = info->exception;
	saved.n = 0;
	if (f) {
		esp_backtrace_frame_t fr = {.pc = f->pc, .sp = f->a1, .next_pc = f->a0, .exc_frame = (void *)f};

		saved.pc[saved.n++] = esp_cpu_process_stack_pc(fr.pc);
		while (saved.n < DEPTH && fr.next_pc && esp_stack_ptr_is_sane(fr.sp) &&
		       esp_backtrace_get_next_frame(&fr)) {
			saved.pc[saved.n++] = esp_cpu_process_stack_pc(fr.pc);
		}
	}
	const char *name = xTaskGetSchedulerState() == taskSCHEDULER_NOT_STARTED ? "boot" : pcTaskGetName(NULL);

	memset(saved.task, 0, sizeof(saved.task));
	for (size_t i = 0; name && name[i] && i < sizeof(saved.task) - 1; i++) {
		char c = name[i];

		saved.task[i] = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ? c : '_';
	}
	saved.magic = MAGIC;
	__real_esp_panic_handler(info);
}

const char *panic_last(void)
{
	static bool read;

	if (!read) {
		read = true;
		esp_reset_reason_t r = esp_reset_reason();

		if (saved.magic == MAGIC && saved.n <= DEPTH &&
		    (r == ESP_RST_PANIC || r == ESP_RST_INT_WDT || r == ESP_RST_TASK_WDT || r == ESP_RST_WDT)) {
			int n = snprintf(last, sizeof(last), "%s-%lu", saved.task[0] ? saved.task : "_",
					 (unsigned long)saved.exception);

			for (uint32_t i = 0; i < saved.n && n < (int)sizeof(last); i++) {
				n += snprintf(last + n, sizeof(last) - n, "-%08lx", (unsigned long)saved.pc[i]);
			}
			printf("HBOX PANIC before this boot: %s\n", last);
		}
		saved.magic = 0;
	}
	return last;
}

void panic_reported(void)
{
	last[0] = '\0';
}
