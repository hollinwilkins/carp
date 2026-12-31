// words a tile reports to the host
enum { R_DONE, R_ISO_BAD, R_ISO_AT, R_ISO_A, R_ISO_B, R_ISO_SWITCHES,
       R_YIELD_CYC, R_YIELD_SW, R_SELF_CYC,
       R_CHAIN_BAD, R_CHAIN1_CYC, R_CHAIN1_SW, R_CHAIN4_CYC, R_CHAIN4_SW,
       R_STREAM_CYC, R_STREAM_IDLE, R_STREAM_BAD, R_TOKEN_CYC, R_LANE_READ,
       R_ST_BAD, R_ST_CYC, R_ST_CYC_STEAL, R_ST_STEPS, R_ST_ASKS, R_ST_LOST, R_ST_WHO, R_ORD_BAD, R_ORD_STOLEN,
       RESULTS = 32 };
#define DUMP 56                 // words a random program leaves: 24 x, 32 f
#define MEM_WORDS (128 + 2 * 8 * DUMP)
