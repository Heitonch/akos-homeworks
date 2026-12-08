#ifndef IDZ5_COMMON_H
#define IDZ5_COMMON_H

#include <stddef.h>

#define IDZ5_MAX_CLIENTS 128
#define IDZ5_MAX_SIZE 100000
#define IDZ5_LINE_SIZE 512
#define IDZ5_MAX_WAITERS 128

typedef enum {
    STRATEGY_READ_OLD = 0,
    STRATEGY_WAIT_NEW = 1
} ReadStrategy;

typedef struct {
    const char *host;
    const char *port;
    int id;
    int operations;
    unsigned int seed;
} ClientOptions;

int parse_integer(const char *text, long min_value, long max_value, long *value);
int connect_to_server(const char *host, const char *port);
int run_reader(const ClientOptions *options);
int run_writer(const ClientOptions *options);
int run_observer(const ClientOptions *options);

#endif
