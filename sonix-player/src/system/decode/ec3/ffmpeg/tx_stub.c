/* This port builds only the float transform codelets. tx.c still lists the
 * double and int32 tables so its generic dispatch compiles; keep them empty
 * rather than pulling the unused transform families in. */
#include "tx_priv.h"

const FFTXCodelet * const ff_tx_codelet_list_double_c[] = { NULL };
const FFTXCodelet * const ff_tx_codelet_list_int32_c[] = { NULL };
