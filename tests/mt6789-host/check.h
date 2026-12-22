/* SPDX-License-Identifier: GPL-2.0 */
/* The host tests' check, counted across test.c, dvfs.c and host.c. */
#pragma once
#include <stdio.h>

extern int fails, checks;

#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        checks++;                                                              \
        if (!(cond)) {                                                         \
            fails++;                                                           \
            printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond);             \
            printf(__VA_ARGS__);                                               \
            printf("\n");                                                      \
        }                                                                      \
    } while (0)

/* dvfs.c */
void TestOppTables(void);
void TestDevinfo(void);
void TestGovernor(void);
void TestOppChanges(void);
void TestOppFailures(void);
void TestDvfs(void);
void TestDvfsFile(const char *Path);

/* host.c */
void TestHost(void);
