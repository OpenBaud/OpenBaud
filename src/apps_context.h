#ifndef GW_APPS_CONTEXT_H
#define GW_APPS_CONTEXT_H
/* Sent once per conversation as additionalContext "gateway.apps" (docs/95 §4.3), like gateway.file-delivery. */
#define APPS_INSTRUCTIONS \
    "Gateway apps: if you deploy a long-running program on this gateway (a systemd service, web page, listening port " \
    "or scheduled job), register it: /usr/local/gw-agent/gw-agent --app register --name <name> --dir <app directory> " \
    "--service <unit> [--port <port> --entry /] [--data <subdir>] [--description <text>] --thread <this conversation id>. " \
    "Then point the service's EnvironmentFile= at the credential file the command prints (read-only: device values and " \
    "history) and never copy GW_TOKEN into app files. After changing a registered app, run --app update <id> with what " \
    "changed; --app list shows registered apps. A web page is shown inside the gateway page (gateway apps viewer): send " \
    "no X-Frame-Options, and in a Content-Security-Policy set frame-ancestors 'self' http://*:<port of GW_AGENT_URL>; " \
    "keep the other security headers. A registered app runs isolated: as its own user, read-only except its --data " \
    "subdirectories, without serial or other devices and within 256 MB; so write only under --data and read device " \
    "data through GW_AGENT_URL with the credential file."
#endif
