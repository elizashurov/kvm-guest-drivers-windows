#ifndef UTILS_H
#define UTILS_H

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

BOOL InstallService();
BOOL UninstallService();
BOOL GetConfiguration();
BOOL ChangeConfig();
BOOL ServiceRun();
BOOL ServiceControl(int ctrl);

void ShowUsage();
__declspec(noreturn) void ErrorHandler(char *s, int err);
void PrintMessage(char *s);
void TraceBalloonRemoval(const char *format, ...);
void TraceBalloonModuleIdentity();
ULONGLONG ElapsedMicroseconds(const LARGE_INTEGER &From, const LARGE_INTEGER &To);

#endif
