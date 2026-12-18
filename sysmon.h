#ifndef SYSMON_H
#define SYSMON_H

#include "db.h"

void sysmonInit(int targetNotBlockedWorkersCount);
void *sysmonMain(void *ptr);

void sysmonScheduleRemoveAfter(StatementRef stmtRef, int afterMs,
                               uint64_t keepGeneration);

#endif
