/* The service's read scope over the engine's reader (reader.h: Laplace::engine_reader). Connections themselves are the
 * reader's (laplace_db, db_connect, db_try in its pg.c); the service only names the connection a request reads on. */
#include "db_bridge.h"
#include "laplace/http.h"

static _Thread_local PGconn *read_master;
static _Thread_local int http_client = -1;

void lpm_http_client(int client) { http_client=client; }

int32_t lpm_cancelled(void *context) {
    (void)context;
    return lp_http_disconnected(http_client);
}

PGresult *lpm_read_try(PGconn *pg,LpSqlId id,Args *args,char *err,size_t errsz){
    if (http_client<0 || pg!=read_master) return db_call_try(pg,id,args,err,errsz);
    return db_call_wait_try(pg,id,args,err,errsz,lp_http_wait_read,http_client);
}

void lpm_read_scope(PGconn *pg,const char *connection){
    read_master=pg;db_note(connection);
}
void lpm_read_end(void){
    if(read_master && !db_read_end(read_master))PQreset(read_master);
    read_master=NULL;
}
