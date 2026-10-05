/**
 *
 * File: log.h
 *
 * Author: Rafal Parysz
 * Date: Wed 30 Sep 2026
 *
 * @brief Interface for log
 */

#ifndef LOG_H
#define LOG_H

#include <errno.h>
#include <stdio.h>

#define LOG_ERR(fmt, ...) fprintf(stderr, "[mem] %s:%d: " fmt "\n", __func__, __LINE__, ##__VA_ARGS__)
#define LOG_SYS_ERR(msg) fprintf(stderr, "[mem] %s:%d: %s: %s\n", __func__, __LINE__, (msg), strerror(errno))

#endif /* LOG_H */
