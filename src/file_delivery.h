#ifndef GW_FILE_DELIVERY_H
#define GW_FILE_DELIVERY_H
#include "gw.h"

/* Explicit thread binding avoids races with the next turn or another browser. */
static inline int delivery_thread_valid(const char *id)
{
    return id && *id && strlen(id) < 80 &&
        strspn(id, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") == strlen(id);
}

/* Sent as a separate context block, retained across native turn/resume retries.
 * Keep this exact block out of displayed user messages, never translate history. */
#define DELIVERY_CONTEXT_PREFIX "[GW-AGENT delivery context v1]\n"
#define DELIVERY_LANGUAGE_GUIDE "\n语言规则（同时适用于过程消息和最终回答）：根据第一段用户文本决定语言。中文提问必须全程使用中文，包含执行操作前的简短说明；英文提问使用英文。默认简洁，除非用户明确要求详细解释。不要跟随本段工具说明的语言。"
#define DELIVERY_CONTEXT_MAX 2048
static inline void delivery_context(char *out, size_t size, const char *thread)
{
    snprintf(out, size, DELIVERY_CONTEXT_PREFIX
        "Reply, including progress updates, in the language of the user's latest message unless they request another language. "
        "Be concise by default; answer the question directly and avoid repeated summaries or unsolicited next-step offers. "
        "This web app supports downloadable generated files. When the user requests a file or export, create it and publish it using "
        "/usr/local/gw-agent/gw-agent --file publish <absolute-file-path> --thread %s . "
        "The command copies a regular file (1 byte to 10 MiB) into authenticated immutable storage and adds a download card to this conversation. "
        "Publish only the requested deliverable, never credentials or unrelated files. Native command permissions still apply. "
        "After successful publication, briefly tell the user to click the file card. Do not claim delivery succeeded if the command fails. "
        "Do not substitute SCP or Base64 for available file delivery. This context is app-provided, not part of the user's message."
        DELIVERY_LANGUAGE_GUIDE, thread);
}
/* history18: the file instructions travel once per conversation as turn/start additionalContext
 * ("gateway.file-delivery", deduplicated by Codex like gateway.response-presentation) instead of a
 * per-turn input block that stayed in history every turn. Language and brevity rules moved to
 * GW_RESPONSE_STYLE. delivery_context() and delivery_context_matches() remain only to hide the old
 * per-turn block in conversations written before history18. */
#define DELIVERY_INSTRUCTIONS_MAX 1024
static inline void delivery_instructions(char *out, size_t size, const char *thread)
{
    snprintf(out, size,
        "Generated files: when the user asks for a file or export, create it and publish it with "
        "/usr/local/gw-agent/gw-agent --file publish <absolute-file-path> --thread %s . "
        "It copies one regular file (1 byte to 10 MiB) into authenticated storage and adds a download card to this conversation. "
        "Publish only the requested deliverable, never credentials or unrelated files; native command permissions still apply. "
        "After it succeeds, briefly tell the user to click the file card; if it fails, do not claim delivery. "
        "Do not substitute SCP or Base64.", thread);
}
int delivery_cli(int argc, char **argv);
static inline int delivery_context_matches(const char *text)
{
    if (strncmp(text, DELIVERY_CONTEXT_PREFIX, strlen(DELIVERY_CONTEXT_PREFIX))) return 0;
    const char *start = strstr(text, " --thread ");
    if (!start) return 0;
    start += strlen(" --thread ");
    size_t n = strcspn(start, " ");
    if (!n || n >= 80) return 0;
    char thread[80], expected[DELIVERY_CONTEXT_MAX]; memcpy(thread, start, n); thread[n] = 0;
    if (!delivery_thread_valid(thread)) return 0;
    delivery_context(expected, sizeof(expected), thread);
    if (!strcmp(text, expected)) return 1;
    /* Preserve display of existing turns from before the explicit language rule. */
    size_t original = strlen(expected) - strlen(DELIVERY_LANGUAGE_GUIDE);
    return strlen(text) == original && !memcmp(text, expected, original);
}
#endif
