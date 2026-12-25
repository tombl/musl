#define LDSO_ARCH "wasm32"

#define REL_SYMBOLIC       R_WASM_ADDR
#define REL_RELATIVE       R_WASM_RELATIVE
#define REL_TABLE_RELATIVE R_WASM_TABLE_RELATIVE
#define REL_DTPMOD         R_WASM_DTPMOD
#define REL_DTPOFF         R_WASM_DTPOFF
#define REL_TPOFF          R_WASM_TPOFF

#define DL_TMAP 1

#define CRTJMP(pc, sp) ((void (*)(long *))(pc))((void *)(sp))
