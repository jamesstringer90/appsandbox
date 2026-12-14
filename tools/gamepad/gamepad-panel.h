#pragma once

#include <wchar.h>

#define PANEL_COUNT(a) (sizeof(a)/sizeof((a)[0]))
#define BG RGB(16,20,29)
#define PANEL RGB(26,33,46)
#define DIM RGB(161,176,198)
#define INK RGB(244,247,252)
#define LINE RGB(51,64,83)
#define MINT RGB(85,230,190)
#define BLUE RGB(116,185,255)
enum { WIDTH=780, HEIGHT=454, MOTOR=110 };

static const wchar_t *const motor_names[]={L"Low",L"High",L"Both"};

typedef struct {
    const wchar_t *source;
    unsigned packet,error;
    int online,vibrating,lt,rt,limit,lx,ly,rx,ry;
    int down[14];
} PanelState;

static void stick(Canvas dc,int x,int sx,int sy,const wchar_t *name,unsigned color)
{
    wchar_t text[64];
    int px=x+sx*61/32768,py=229-sy*61/32768;
    label(dc,x,138,bold,DIM,name);
    box(dc,x-65,164,131,131,131,LINE);
    box(dc,x-63,166,127,127,127,BG);
    box(dc,x-63,229,127,1,0,LINE);
    box(dc,x,166,1,127,0,LINE);
    box(dc,px-7,py-7,15,15,15,color);
    swprintf(text,PANEL_COUNT(text),L"%6d  %6d",sx,sy);
    label(dc,x,314,mono,INK,text);
}

static void trigger(Canvas dc,int x,int v,int limit,const wchar_t *name,unsigned color)
{
    wchar_t text[12];
    swprintf(text,PANEL_COUNT(text),L"%d",v);
    label(dc,x,86,bold,DIM,name);
    box(dc,x+25,81,200,11,10,LINE);
    if (v) box(dc,x+25,81,2+v*198/limit,11,10,color);
    label(dc,x+254,86,mono,INK,text);
}

static void draw_panel(Canvas dc,unsigned slot,const PanelState *state,const wchar_t *system)
{
    static const struct { int x,y,width;const wchar_t *name;unsigned color; } keys[]={
        {115,140,86,L"LB",MINT},
        {665,140,86,L"RB",BLUE},
        {115,185,40,L"\x2191",MINT},
        {115,273,40,L"\x2193",MINT},
        {71,229,40,L"\x2190",MINT},
        {159,229,40,L"\x2192",MINT},
        {665,273,40,L"A",RGB(110,232,149)},
        {709,229,40,L"B",RGB(255,123,131)},
        {621,229,40,L"X",BLUE},
        {665,185,40,L"Y",RGB(254,207,91)},
        {115,317,86,L"LS",MINT},
        {665,317,86,L"RS",BLUE},
        {390,206,72,L"View",MINT},
        {390,252,72,L"Menu",BLUE}
    };
    wchar_t text[128];
    box(dc,0,0,WIDTH,HEIGHT,0,BG);
    swprintf(text,PANEL_COUNT(text),L"Gamepad  %u",slot+1);
    label(dc,113,31,large,INK,text);
    if (state->online)
        swprintf(text,PANEL_COUNT(text),L"%ls   /   SLOT %u   /   PACKET %u",state->source,slot,state->packet);
    else swprintf(text,PANEL_COUNT(text),L"%ls",L"OFFLINE");
    label(dc,575,32,mono,state->online?MINT:DIM,text);
    box(dc,24,62,732,284,18,PANEL);
    trigger(dc,71,state->lt,state->limit,L"LT",MINT);
    trigger(dc,452,state->rt,state->limit,L"RT",BLUE);
    stick(dc,265,state->lx,state->ly,L"Left stick",MINT);
    stick(dc,515,state->rx,state->ry,L"Right stick",BLUE);
    for (unsigned i=0;i<PANEL_COUNT(keys);++i) {
        int width=keys[i].width,h=width==40?40:32;
        int down=state->down[i];
        box(dc,keys[i].x-width/2,keys[i].y-h/2,width,h,h,down?keys[i].color:LINE);
        label(dc,keys[i].x,keys[i].y,bold,down?BG:keys[i].color,keys[i].name);
    }
    label(dc,390,366,normal,DIM,system);
    if (state->online && state->error)
        swprintf(text,PANEL_COUNT(text),L"Vibration error %u",state->error);
    else swprintf(text,PANEL_COUNT(text),L"%ls",!state->online?L"Press a face button in the focused VM":
        state->vibrating?L"Vibrating...":L"Vibration test   /   0.7 seconds");
    label(dc,185,413,normal,state->online?INK:MINT,text);
}
