#ifndef GW_SETTINGS_H
#define GW_SETTINGS_H
#include "gw.h"

/* No Codex RPCs: this bootstrap configuration remains usable before Codex starts.
 * Load/save run before serving or on the existing disk worker. */
typedef struct {
    char model[128], base_url[512], key[2048], provider[128];
    unsigned revision;
    int override, keyless, configured, invalid;
} model_settings;
void settings_init(void);
void settings_model_copy(model_settings *out);
/* Optional app-server overrides. Caller closes the catalog fd (if >= 0)
 * after spawn and frees the optional skills argument. */
int settings_codex_profile(const model_settings *model, char **skills_arg);
int settings_provider_id(char out[GW_SECURITY_ID_LEN + 1]);
cJSON *settings_snapshot(void); /* never returns credentials */
/* Private options for the basic Responses probe. The caller wipes values before freeing. */
cJSON *settings_native_probe_options(const model_settings *model);
int settings_save_model(const cJSON *req, cJSON **result);
#endif
