/* The macros for the generated code (gen/websocket.h, gen/websocket_impl.c), given to every file with
   -DEBM_C_CONFIG_HEADER='"ebm_config.h"' (build.sh). See web/doc/content/docs/rebrgen/c_output.md. */
#define EBM_C_ENCODER_GROW 1 /* EncoderInput.grow makes the buffer larger */

/* every failure gives a struct EbmError to wsio.c */
struct EbmError;
void ws_on_error(const struct EbmError* e);
#define EBM_EMIT_ERROR_INFO(info) ws_on_error(info)
