/* The example of include/vecwell.h as a C program. It has no C++ header, so a mistake in the header
 * that only C sees stops the build. */
#include <stdio.h>
#include <string.h>

#include "vecwell.h"

int run_c_example(const char* folder, char* found, size_t found_size);

static int call(vecwell_db db, const char* name, const char* text, char** answer) {
  return vecwell_call(db, name, text, strlen(text), answer, NULL);
}

/* Returns 0 if every step worked, or the number of the step that failed. */
int run_c_example(const char* folder, char* found, size_t found_size) {
  static const float kNumbers[4] = {0.1f, 0.2f, 0.3f, 0.4f};
  const char* rows = "{\"collection\": \"docs\", \"rows\": [{\"id\": \"b\"}, {\"id\": \"c\"}]}";
  vecwell_db db;
  char* answer;
  size_t length;
  if (vecwell_open(folder, NULL, 0, &db, &answer, &length) != VECWELL_OK) return 1;
  if (length != 2 || strcmp(answer, "{}") != 0) return 2;
  vecwell_free(answer);
  if (call(db, "collections/create", "{\"name\": \"docs\", \"vectors\": {\"v1\": {\"dim\": 2, \"metric\": \"dot\"}}}", NULL) != VECWELL_OK) return 3;
  if (call(db, "rows/put", "{\"collection\": \"docs\", \"rows\": [{\"id\": \"a\", \"vector\": [0.1, 0.2]}]}", NULL) != VECWELL_OK) return 4;
  if (vecwell_put_vectors(db, rows, strlen(rows), NULL, kNumbers, 2, 2, NULL, NULL) != VECWELL_OK) return 5;
  if (call(db, "search", "{\"collection\": \"docs\", \"vector\": [1, 1], \"k\": 1}", &answer) != VECWELL_OK) return 6;
  snprintf(found, found_size, "%s", answer);
  vecwell_free(answer);
  if (call(db, "rows/putt", "{}", &answer) != VECWELL_ERROR) return 7;
  vecwell_free(answer);
  return vecwell_close(db, NULL, NULL) == VECWELL_OK ? 0 : 8;
}
