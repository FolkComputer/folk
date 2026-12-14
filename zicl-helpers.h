#pragma once

#include <libzicl.h>

void folkZiclAssert(int rc);
const char *ziclString(Zicl_Val val);
const char *ziclGetString(Zicl_Val value, int *len);
int ziclEquals(Zicl_Val a, Zicl_Val b);