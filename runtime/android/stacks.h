#ifndef ANDROID_STACKS_H
#define ANDROID_STACKS_H
#include <stdio.h>
void stacks_print(FILE *out, int process);
void maps_print(FILE *out);
void binder_print(FILE *out);                  // in binder.c     // of one, or with 0 of all
#endif
