/*
 * hxql_tool.h - the hxql command-line tool, as a function: all of it is
 * hxql_main, which reads `in`, writes `out` and `err`, and returns the exit
 * status (0 success, 1 an hxql error, 2 a usage error). main() only calls
 * it, so tests run it in-process.
 *
 * Public domain (CC0). No warranty.
 */
#ifndef HXQL_TOOL_H
#define HXQL_TOOL_H

#include <stdio.h>

int hxql_main(int argc, char **argv, FILE *in, FILE *out, FILE *err);

#endif /* HXQL_TOOL_H */
