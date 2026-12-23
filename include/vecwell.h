/* vecwell: a vector database in one folder. This is the complete C interface.
 *
 * Every operation is one call of vecwell_call() with a name and a text in JSON. The names, the
 * texts and the answers are in docs/API.md. Example, without checks for errors:
 *
 *     vecwell_db db;
 *     char* answer;
 *     size_t length;
 *     vecwell_open("./data", NULL, 0, &db, &answer, &length);
 *     vecwell_free(answer);
 *     const char* text = "{\"collection\": \"docs\", \"rows\": [{\"id\": \"a\", \"vector\": [0.1, 0.2]}]}";
 *     if (vecwell_call(db, "rows/put", text, strlen(text), &answer, &length) != VECWELL_OK) {
 *       fprintf(stderr, "%s\n", answer);
 *     }
 *     vecwell_free(answer);
 *     vecwell_close(db, NULL, NULL);
 *
 * RESULTS. Each function returns VECWELL_OK or VECWELL_ERROR.
 *
 * ANSWERS. `answer` gets a text in JSON (UTF-8), after a success and after an error. After an error it
 * is {"error": {"code": "...", "message": "...", "row": 2}}. "row" is there only if one row of the
 * request is wrong: its position in "rows", and the first row has position 0. docs/API.md lists the
 * codes. The text ends with a zero byte, which `answer_length` does not count. Give it back with
 * vecwell_free(). If there is no memory for the text, `answer` gets NULL. Both `answer` and
 * `answer_length` may be NULL if you do not want them.
 *
 * TEXTS THAT YOU GIVE. A pointer and a length. The library does not need a zero byte at the end, and
 * it does not keep the pointer after the function returns. NULL with length 0 means {}. One text has
 * at most 64 MiB. Names of folders, calls and fields are normal C strings with a zero byte.
 *
 * THREADS. Every function may run in many threads at the same time, also on the same database, also
 * vecwell_close(). A call can take long, so a program in Python must release its global lock for it.
 *
 * PROCESSES. One folder belongs to one process at a time. Another process gets the error "locked".
 * After a fork(), only the parent can use its databases.
 *
 * No C++ exception and no signal handler ever leaves the library.
 */
#ifndef VECWELL_H
#define VECWELL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VECWELL_OK 0
#define VECWELL_ERROR 1

/* An open database. It is a number and no pointer: a call with a closed one is an error and never
 * reads freed memory. 0 is never an open database. */
typedef uint64_t vecwell_db;

/* Opens the database in `folder`, and creates it if there is none.
 *
 * `options` is a text in JSON, or NULL with length 0. It has one key:
 *   "backup_dir"   an existing folder. The call "admin/backup" writes below it, and is refused without it
 *
 * Both folders can be relative names. They stay the same folders if the program changes its working
 * folder later.
 *
 * After a success, `db` has the database and the answer is {}. After an error, `db` is 0.
 * Opening the same folder twice in one process gives two numbers for the same database. The folder
 * is free when both are closed. */
int vecwell_open(const char* folder, const char* options, size_t options_length, vecwell_db* db,
                 char** answer, size_t* answer_length);

/* Runs one call, for example "rows/put", "search" or "stats".
 *
 * Calls for one collection have its name in the text: {"collection": "docs", ...}.
 * With "durability": "disk", which is the default, a successful write survives a power cut. */
int vecwell_call(vecwell_db db, const char* name, const char* json, size_t json_length,
                 char** answer, size_t* answer_length);

/* The same as vecwell_call(db, "rows/put", ...), but the vectors come as numbers and not as text. This
 * is about 20 times faster. (There is no such function for a search: it would save only 7%.)
 *
 *   field    the vector field, or NULL for the default field of the collection
 *   numbers  rows * dim numbers of 32 bits, one row after the other, at an address that is right for a
 *            float. NULL is allowed for 0 rows
 *   rows     the number of rows, the same as in the text
 *   dim      the size of one vector
 *
 * Vector number i belongs to row number i of the text. A row must not have the same vector field in
 * the text too. Other vector fields may be in the text. The library copies the numbers before the
 * function returns. For rows without a vector, use vecwell_call().
 *
 *     float numbers[4] = {0.1f, 0.2f, 0.3f, 0.4f};
 *     const char* text = "{\"collection\": \"docs\", \"rows\": [{\"id\": \"a\"}, {\"id\": \"b\"}]}";
 *     vecwell_put_vectors(db, text, strlen(text), NULL, numbers, 2, 2, &answer, &length);
 */
int vecwell_put_vectors(vecwell_db db, const char* json, size_t json_length, const char* field,
                        const float* numbers, size_t rows, size_t dim, char** answer,
                        size_t* answer_length);

/* The same for vecwell_call(db, "rows/set", ...): it replaces only this vector of each row, and the
 * other values that the text names. A row that does not exist is in "missing" of the answer. */
int vecwell_set_vectors(vecwell_db db, const char* json, size_t json_length, const char* field,
                        const float* numbers, size_t rows, size_t dim, char** answer,
                        size_t* answer_length);

/* Reads and checks every file of a database that nobody has open, and never changes one. For an open
 * database, use vecwell_call(db, "admin/check", ...).
 *
 *     {"ok": false, "open_error": "damaged: ...", "problems": ["..."], "notes": ["..."]}
 *
 * "problems" has one text for each fault, and "ok" is true if there is none. "open_error" says why
 * vecwell_open() would refuse the folder, or is null. "notes" are no faults. If the check itself has
 * worked, the result is VECWELL_OK, also with "ok": false. The program `vecwell salvage` writes the
 * rows that are still valid to a new folder. */
int vecwell_check_folder(const char* folder, char** answer, size_t* answer_length);

/* Closes the database. Other calls that run now end with a success or an error. Waits of
 * "admin/purge" end at once. A program that ends without this call loses no write with
 * "durability": "disk". */
int vecwell_close(vecwell_db db, char** answer, size_t* answer_length);

/* Gives back the memory of an answer. NULL is allowed. */
void vecwell_free(char* answer);

/* For example "0.1.0". Do not free it. */
const char* vecwell_version(void);

#ifdef __cplusplus
}
#endif

#endif /* VECWELL_H */
