#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct BandageGbzSession BandageGbzSession;
typedef struct BandageGbzSubgraph BandageGbzSubgraph;

typedef struct BandageGbzPathInfo {
    const char *sample;
    const char *contig;
    uint32_t haplotype;
    uint64_t fragment;
    uint64_t length_bp;
    uint8_t is_indexed;
} BandageGbzPathInfo;

typedef struct BandageGbzPathList {
    const BandageGbzPathInfo *items;
    size_t count;
} BandageGbzPathList;

typedef struct BandageGbzNode {
    uint64_t id;
    const char *seq;
    size_t seq_len;
    uint64_t hap_count;
} BandageGbzNode;

typedef struct BandageGbzEdge {
    uint64_t from_id;
    uint8_t from_rev;
    uint64_t to_id;
    uint8_t to_rev;
} BandageGbzEdge;

typedef struct BandageGbzWalkStep {
    uint64_t node_id;
    uint8_t is_rev;
} BandageGbzWalkStep;

typedef struct BandageGbzWalk {
    const char *sample;
    const char *contig;
    uint32_t haplotype;
    uint64_t seq_start;
    uint64_t seq_end;
    uint8_t has_coords;
    uint8_t is_query_path;
    uint64_t weight;
    size_t step_offset;
    size_t step_count;
} BandageGbzWalk;

typedef enum BandageGbzSnarlMode {
    BGZ_SNARLS_NONE = 0,
    BGZ_SNARLS_CONTAINED = 1,
    BGZ_SNARLS_OVERLAPPING = 2
} BandageGbzSnarlMode;

uint32_t bgz_ffi_abi_version(void);
void bgz_string_free(char *s);

BandageGbzSession *bgz_open(const char *path, char **err_out);
void bgz_close(BandageGbzSession *session);

uint8_t bgz_is_sqlite(const BandageGbzSession *session);
uint64_t bgz_total_nodes(const BandageGbzSession *session);
uint64_t bgz_total_paths(const BandageGbzSession *session);

const BandageGbzPathList *bgz_list_paths(BandageGbzSession *session, char **err_out);
void bgz_path_list_free(const BandageGbzPathList *list);

BandageGbzSubgraph *bgz_extract_region(
    BandageGbzSession *session,
    const char *sample,
    int64_t haplotype,
    const char *contig,
    uint64_t start_bp,
    uint64_t end_bp,
    uint32_t context_bp,
    uint32_t snarl_mode,
    uint64_t max_nodes,
    char **err_out);

BandageGbzSubgraph *bgz_extract_nodes(
    BandageGbzSession *session,
    const uint64_t *node_ids,
    size_t node_id_count,
    uint32_t context_bp,
    uint32_t snarl_mode,
    uint64_t max_nodes,
    char **err_out);

BandageGbzSubgraph *bgz_extract_entire(
    BandageGbzSession *session,
    uint64_t max_nodes,
    char **err_out);

size_t bgz_subgraph_node_count(const BandageGbzSubgraph *sub);
const BandageGbzNode *bgz_subgraph_nodes(const BandageGbzSubgraph *sub);
size_t bgz_subgraph_edge_count(const BandageGbzSubgraph *sub);
const BandageGbzEdge *bgz_subgraph_edges(const BandageGbzSubgraph *sub);
size_t bgz_subgraph_walk_count(const BandageGbzSubgraph *sub);
const BandageGbzWalk *bgz_subgraph_walks(const BandageGbzSubgraph *sub);
size_t bgz_subgraph_walk_step_count(const BandageGbzSubgraph *sub);
const BandageGbzWalkStep *bgz_subgraph_walk_steps(const BandageGbzSubgraph *sub);
void bgz_subgraph_free(BandageGbzSubgraph *sub);

uint8_t bgz_create_db_from_file(
    const char *gbz_path,
    const char *out_db_path,
    const char *ref_samples_space_sep,
    char **err_out);

uint8_t bgz_write_synthetic_test_gbz(
    const char *out_gbz_path,
    uint8_t pggb_haplotype_only,
    char **err_out);

#ifdef __cplusplus
}
#endif
