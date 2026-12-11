/* SPDX-License-Identifier: 0BSD */
#include "dynarmic/backend/block_range_index.h"

#include <stdlib.h>

struct dynarmic_block_range_node {
    struct dynarmic_block_range_node *left, *right;
    uint64_t first, last, location, max_last;
    unsigned height;
};

struct dynarmic_block_range_chunk {
    struct dynarmic_block_range_chunk *next;
    unsigned used;
    struct dynarmic_block_range_node nodes[256];
};

static struct dynarmic_block_range_node *allocate_node(struct dynarmic_block_range_index *index) {
    struct dynarmic_block_range_chunk *chunk = index->chunks;
    if (!chunk || chunk->used == sizeof chunk->nodes / sizeof chunk->nodes[0]) {
        chunk = malloc(sizeof *chunk);
        if (!chunk) return NULL;
        chunk->next = index->chunks;
        chunk->used = 0;
        index->chunks = chunk;
    }
    return &chunk->nodes[chunk->used++];
}

static unsigned height(const struct dynarmic_block_range_node *node) {
    return node ? node->height : 0;
}

static void update(struct dynarmic_block_range_node *node) {
    const unsigned left = height(node->left), right = height(node->right);
    node->height = 1 + (left > right ? left : right);
    node->max_last = node->last;
    if (node->left && node->left->max_last > node->max_last)
        node->max_last = node->left->max_last;
    if (node->right && node->right->max_last > node->max_last)
        node->max_last = node->right->max_last;
}

static struct dynarmic_block_range_node *rotate_left(struct dynarmic_block_range_node *node) {
    struct dynarmic_block_range_node *next = node->right;
    node->right = next->left;
    next->left = node;
    update(node);
    update(next);
    return next;
}

static struct dynarmic_block_range_node *rotate_right(struct dynarmic_block_range_node *node) {
    struct dynarmic_block_range_node *next = node->left;
    node->left = next->right;
    next->right = node;
    update(node);
    update(next);
    return next;
}

static int compare(uint64_t first, uint64_t last, uint64_t location,
                   const struct dynarmic_block_range_node *node) {
    if (first != node->first) return first < node->first ? -1 : 1;
    if (last != node->last) return last < node->last ? -1 : 1;
    if (location != node->location) return location < node->location ? -1 : 1;
    return 0;
}

static struct dynarmic_block_range_node *insert(struct dynarmic_block_range_index *index,
                                               struct dynarmic_block_range_node *node,
                                               uint64_t first, uint64_t last,
                                               uint64_t location, int *success) {
    if (!node) {
        node = allocate_node(index);
        if (!node) {
            *success = 0;
            return NULL;
        }
        *node = (struct dynarmic_block_range_node){
            .first = first, .last = last, .location = location,
            .max_last = last, .height = 1,
        };
        return node;
    }
    const int order = compare(first, last, location, node);
    if (order < 0)
        node->left = insert(index, node->left, first, last, location, success);
    else if (order > 0)
        node->right = insert(index, node->right, first, last, location, success);
    else
        return node;
    if (!*success) return node;
    if (last > node->max_last) node->max_last = last;
    const unsigned left = height(node->left), right = height(node->right);
    node->height = 1 + (left > right ? left : right);
    if (left > right + 1) {
        if (height(node->left->right) > height(node->left->left))
            node->left = rotate_left(node->left);
        return rotate_right(node);
    }
    if (right > left + 1) {
        if (height(node->right->left) > height(node->right->right))
            node->right = rotate_right(node->right);
        return rotate_left(node);
    }
    return node;
}

int dynarmic_block_range_add(struct dynarmic_block_range_index *index,
                            uint64_t first, uint64_t last, uint64_t location) {
    int success = 1;
    if (first <= last)
        index->root = insert(index, index->root, first, last, location, &success);
    return success;
}

void dynarmic_block_range_clear(struct dynarmic_block_range_index *index) {
    struct dynarmic_block_range_chunk *chunk = index->chunks;
    while (chunk) {
        struct dynarmic_block_range_chunk *next = chunk->next;
        free(chunk);
        chunk = next;
    }
    index->chunks = NULL;
    index->root = NULL;
}

static void query(const struct dynarmic_block_range_node *node,
                  uint64_t first, uint64_t last,
                  dynarmic_block_range_visit visit, void *context) {
    if (!node || node->max_last < first) return;
    query(node->left, first, last, visit, context);
    if (node->first > last) return;
    if (node->last >= first) visit(node->location, context);
    query(node->right, first, last, visit, context);
}

void dynarmic_block_range_query(const struct dynarmic_block_range_index *index,
                               uint64_t first, uint64_t last,
                               dynarmic_block_range_visit visit, void *context) {
    if (first <= last) query(index->root, first, last, visit, context);
}
