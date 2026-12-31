#ifndef KYTY_HYBRID_KYTYGPUDRAWPACKET_H_
#define KYTY_HYBRID_KYTYGPUDRAWPACKET_H_

/* Draws of one material as one command buffer packet, written by native code in the game's process
 * that knows what each draw changed since the one before it.
 *
 * A type-3 NOP whose payload is a KytyGpuDrawGroup followed by `draws` rows. A row sets the
 * registers its draw changes and draws; nothing else is set between the rows. So a draw's state is
 * what the registers hold when its row is reached, as with the register packets it stands for: the
 * shader arguments are whole, in the user data registers and in the memory these point to. */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KYTY_GPU_DRAW_GROUP_MAGIC   0x47524441u /* "ADRG" */
#define KYTY_GPU_DRAW_GROUP_VERSION 1u
/* As version 1, with a table of KytyGpuDrawRange after the rows; its length is what the packet has
 * left. */
#define KYTY_GPU_DRAW_GROUP_VERSION_RANGES 2u
#define KYTY_GPU_DRAW_GROUP_STAGES  4u
#define KYTY_GPU_DRAW_NO_TABLE      0xffu

/* The user data registers of a shader stage that every row sets. */
typedef struct KytyGpuDrawStage {
	uint16_t first_register; /* a shader register, as in SET_SH_REG */
	uint8_t  words;
	/* The word of a row's user data that begins the address of the stage's argument table, the
	 * arguments that did not fit into registers; KYTY_GPU_DRAW_NO_TABLE without one. */
	uint8_t  table_word;
	uint32_t table_words;
	/* A bit for each word of the user data and of the table in which a draw of the group differs
	 * from the draw before it, the first row from what was set before the packet. The last bit of
	 * the table's stands for all words from there on. The address of the table and those of the
	 * vertex descriptors and offsets are new for every draw and have no bit: what they point to is
	 * compared. All other words are the same in the whole group. A stage with all its arguments in
	 * memory has the two registers of their address, both marked, and nothing else is told. */
	uint32_t changed_words;
	uint32_t changed_table[2];
} KytyGpuDrawStage;

enum {
	KYTY_GPU_DRAW_GROUP_VERTICES = 1u, /* the vertex descriptors or offsets differ */
	KYTY_GPU_DRAW_GROUP_INDIRECT = 2u, /* every draw takes its arguments from memory */
};

typedef struct KytyGpuDrawGroup {
	uint32_t         magic;
	uint8_t          version;
	uint8_t          stages;
	uint16_t         flags;
	uint16_t         draws;
	uint16_t         row_words;
	KytyGpuDrawStage stage[KYTY_GPU_DRAW_GROUP_STAGES];
} KytyGpuDrawGroup;

enum { /* registers a row sets; the field of one that it does not set is 0 */
	KYTY_GPU_DRAW_FIRST_VERTEX = 1u,
	KYTY_GPU_DRAW_INSTANCES    = 2u,
	KYTY_GPU_DRAW_INDEX_BASE   = 4u,
	KYTY_GPU_DRAW_INDEX_COUNT  = 8u,
	KYTY_GPU_DRAW_INDEX_TYPE   = 16u,
	KYTY_GPU_DRAW_ARGUMENTS    = 32u,
	/* Not a register: the draw is of draw[2] ranges, from number draw[1] of the table on. */
	KYTY_GPU_DRAW_RANGES       = 64u,
};

/* A part of the index buffer bound to the draw. One that reaches past the buffer is not drawn. */
typedef struct KytyGpuDrawRange {
	uint32_t first_index;
	uint32_t index_count;
	int32_t  base_vertex; /* added to first_vertex */
	/* The instances it draws, in place of the row's. The vertex shader counts them from
	 * first_instance, not from 0. */
	uint32_t first_instance;
	uint32_t instances;
} KytyGpuDrawRange;

/* The user data of the stages follows, in their order. */
typedef struct KytyGpuDrawRow {
	uint32_t sets;
	uint32_t draw[4]; /* the body of DRAW_INDEX_OFFSET_2, or of DRAW_INDEX_INDIRECT */
	uint32_t first_vertex;
	uint32_t instances;
	uint32_t index_base[2];
	uint32_t index_count; /* of the index buffer */
	uint32_t index_type;
	uint32_t arguments[2]; /* the base address of indirect ones */
} KytyGpuDrawRow;

/* The packet version the renderer reads. A renderer without this function reads none: the draws have
 * to be written as register packets. */
__attribute__((visibility("default"))) uint32_t KytyGpuDrawPacketVersion(void);

/* The newest packet version the renderer reads beside that one. A renderer without this function reads
 * no ranges. */
__attribute__((visibility("default"))) uint32_t KytyGpuDrawPacketNewestVersion(void);

#ifdef __cplusplus
}
#endif

#endif /* KYTY_HYBRID_KYTYGPUDRAWPACKET_H_ */
