/**
 *
 * File: allocator.h
 *
 * Author: Rafal Parysz
 * Date: Mon 28 Sep 2026
 *
 * @brief Interface for allocator
 */

#ifndef ALLOCATOR_H
#define ALLOCATOR_H

#include <stddef.h>

#ifdef __cplusplus
extern "C"
{
#endif

/**
 * @typedef allocator_t
 * @brief [TODO:description]
 *
 */
typedef struct allocator_t allocator_t;

/**
 * @typedef allocator_backend_id_t
 * @brief [TODO:description]
 *
 */
typedef enum
{
  MEM_BACKEND_ID_MMAP,
  MEM_BACKEND_ID_FREELIST,
} mem_backend_id_t;

/**
 * @brief [TODO:description]
 *
 * @return [TODO:return]
 */
allocator_t* mem_create(const mem_backend_id_t id);

/**
 * @brief [TODO:description]
 *
 * @param a [TODO:parameter]
 */
void mem_destroy(allocator_t* a);

/**
 * @brief [TODO:description]
 *
 * @param a [TODO:parameter]
 * @param size [TODO:parameter]
 */
void* mem_alloc(allocator_t* a, size_t size);

/**
 * @brief [TODO:description]
 *
 * @param a [TODO:parameter]
 * @param ptr [TODO:parameter]
 */
void mem_free(allocator_t* a, void* ptr);

/**
 * @brief [TODO:description]
 *
 * @param a [TODO:parameter]
 * @return [TODO:return]
 */
size_t mem_live_allocations(const allocator_t* a);

/**
 * @brief [TODO:description]
 *
 * @param a [TODO:parameter]
 * @return [TODO:return]
 */
size_t mem_bytes_mapped(const allocator_t* a);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* MEM_ALLOCATOR_H */
