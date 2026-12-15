/* Laplace-MCP HTTP API. The caller sends content or an ID. This process maps tier 0,
 * names the entity, and asks the Laplace database. The caller is not linked to Postgres. */
#ifndef LPM_API_H
#define LPM_API_H

int api_serve(const char *host, int port);
int api_serve_with_token(const char *host, int port, const char *token_file);
int api_mcp_stdio(void);

#endif
