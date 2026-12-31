#pragma once
// Canonical home for updates, project links and issue reports.
#include <stdbool.h>
#include <stddef.h>
#define VICTOR_REPOSITORY "retropcp/PokeLA-Victor"
#define VICTOR_URL "https://github.com/" VICTOR_REPOSITORY
#define VICTOR_RELEASES "https://api.github.com/repos/" VICTOR_REPOSITORY "/releases/latest"
#ifdef __cplusplus
extern "C" {
#endif
// A GitHub bug-report form URL (runtime/crash_report.c): prefilled with this PC's version, OS, CPU/RAM, GPU,
// mods and the log note; what/title/report_dir override the crash details (NULL = the About page's generic report).
bool rt_bug_report_url(char *out, size_t cap, const char *title, const char *what, const char *log_path,
                       const char *report_dir);
#ifdef __cplusplus
}
#endif
