/* The ABI owns selection, replay and realization on a single chess lane. */
#include "api_internal.h"

static void chess_request(int c,const char *operation,const char *body){
    char error[512]={0};
    LpEngineHandle *h=api_engine(error,sizeof error);
    if(!h){api_reply_error(c,503,"Engine unavailable",error);return;}
    LpEngineChessDocument answer={0};
    int rc=lp_engine_chess_document(h,operation,body,NULL,lpm_cancelled,NULL,&answer,error,sizeof error);
    if(rc)api_reply_error(c,503,"Chess read failed",error);
    else api_http(c,answer.status,answer.json);
    lp_engine_chess_document_free(&answer);
}

void on_chess_position(int c,const char *body){chess_request(c,"chess_position",body);}
void on_chess_game_openings(int c,const char *body){chess_request(c,"chess_game_openings",body);}
void on_chess_tablebase(int c,const char *body){chess_request(c,"chess_tablebase",body);}
void on_chess_play(int c,const char *body){chess_request(c,"chess_play",body);}
void on_chess_players(int c,const char *body){chess_request(c,"chess_players",body);}
void on_chess_player(int c,const char *body){chess_request(c,"chess_player",body);}
void on_chess_games(int c,const char *body){chess_request(c,"chess_games",body);}
void on_chess_game(int c,const char *body){chess_request(c,"chess_game",body);}
void on_chess_game_audit(int c,const char *body){chess_request(c,"chess_game_audit",body);}
void on_chess_player_audit(int c,const char *body){chess_request(c,"chess_player_audit",body);}
