#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <linux/input.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>
#include <xcb/xcb.h>
#include "protocol.h"

#define RGB(r,g,b) (((r)<<16)|((g)<<8)|(b))
typedef xcb_pixmap_t Canvas;
typedef struct { xcb_font_t id; int width,height; } Font;
static Font normal,bold,large,mono;
static xcb_connection_t *display;
static xcb_screen_t *screen;
static xcb_gcontext_t gc;
static xcb_atom_t protocols,delete_window;
static Canvas canvas;

static void box(Canvas dc,int x,int y,int w,int h,int radius,unsigned color)
{
    xcb_change_gc(display,gc,XCB_GC_FOREGROUND,&color);
    if (w==h && radius==w) {
        xcb_arc_t circle={x,y,w,h,0,360*64};
        xcb_poly_fill_arc(display,dc,gc,1,&circle);
    } else {
        xcb_rectangle_t rect={x,y,w,h};
        xcb_poly_fill_rectangle(display,dc,gc,1,&rect);
    }
}

static void label(Canvas dc,int x,int y,Font font,unsigned color,const wchar_t *str)
{
    uint8_t text[256]={0};
    unsigned len=wcslen(str);
    if (len>sizeof(text)-2) return;
    text[0]=len;
    for (unsigned i=0;i<len;++i)
        text[i+2]=str[i]>=0x2190 && str[i]<=0x2193 ? "<^>v"[str[i]-0x2190] : (uint8_t)str[i];
    uint32_t style[]={color,font.id};
    xcb_change_gc(display,gc,XCB_GC_FOREGROUND|XCB_GC_FONT,style);
    xcb_poly_text_8(display,dc,gc,x-(int)len*font.width/2,y+font.height/3,len+2,text);
}

#include "gamepad-panel.h"

typedef struct {
    xcb_window_t window;
    int fd,effect,dirty,dropped;
    unsigned guide,share;
    uint64_t stop;
    PanelState state;
} Pad;

static Pad pads[INPUT_PAD_SLOTS];

static uint64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC,&t);
    return (uint64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}

static void paint(Pad *pad)
{
    wchar_t system[96];
    swprintf(system,PANEL_COUNT(system),L"Linux evdev   /   Guide  %u      Share  %u",pad->guide,pad->share);
    draw_panel(canvas,pad-pads,&pad->state,system);
    for (int i=0;i<3;++i) {
        int x=371+i*132;
        box(canvas,x,395,121,36,12,pad->state.online?LINE:PANEL);
        label(canvas,x+60,413,bold,pad->state.online?INK:DIM,motor_names[i]);
    }
    xcb_copy_area(display,canvas,pad->window,gc,0,0,0,0,WIDTH,HEIGHT);
    pad->dirty=0;
}

static void pulse(Pad *pad,int mode)
{
    if (pad->fd<0) return;
    struct ff_effect effect={.type=FF_RUMBLE,.id=pad->effect,.replay.length=700};
    effect.u.rumble.strong_magnitude=mode==1?0:43000;
    effect.u.rumble.weak_magnitude=mode==0?0:43000;
    pad->dirty=1;
    if (ioctl(pad->fd,EVIOCSFF,&effect)<0) { pad->state.error=errno;return; }
    pad->effect=effect.id;
    struct input_event play={.type=EV_FF,.code=effect.id,.value=1};
    if (write(pad->fd,&play,sizeof(play))!=sizeof(play)) { pad->state.error=errno;return; }
    pad->state.error=0;
    pad->stop=now_ms()+700;
    pad->state.vibrating=1;
}

static void open_window(Pad *pad)
{
    unsigned slot=pad-pads;
    char title[96];
    snprintf(title,sizeof(title),"App Sandbox Virtual Gamepad  -  Linux slot %u",slot);
    int x=(screen->width_in_pixels-2*WIDTH)/2+(slot%2)*WIDTH;
    int y=(screen->height_in_pixels-2*(HEIGHT+42))/2+(slot/2)*(HEIGHT+42);
    uint32_t attrs[]={BG,XCB_EVENT_MASK_EXPOSURE|XCB_EVENT_MASK_BUTTON_PRESS};
    pad->window=xcb_generate_id(display);
    xcb_create_window(display,screen->root_depth,pad->window,screen->root,x<0?0:x,y<0?0:y,
        WIDTH,HEIGHT,0,XCB_WINDOW_CLASS_INPUT_OUTPUT,screen->root_visual,
        XCB_CW_BACK_PIXEL|XCB_CW_EVENT_MASK,attrs);
    uint32_t hints[18]={ (1u<<2)|(1u<<4)|(1u<<5),0,0,0,0,WIDTH,HEIGHT,WIDTH,HEIGHT };
    xcb_change_property(display,XCB_PROP_MODE_REPLACE,pad->window,XCB_ATOM_WM_NORMAL_HINTS,
        XCB_ATOM_WM_SIZE_HINTS,32,18,hints);
    xcb_change_property(display,XCB_PROP_MODE_REPLACE,pad->window,XCB_ATOM_WM_NAME,
        XCB_ATOM_STRING,8,strlen(title),title);
    xcb_change_property(display,XCB_PROP_MODE_REPLACE,pad->window,protocols,XCB_ATOM_ATOM,32,1,&delete_window);
    xcb_map_window(display,pad->window);
    pad->dirty=1;
}

static void disconnect_pad(Pad *pad)
{
    if (pad->fd>=0) close(pad->fd);
    *pad=(Pad){.window=pad->window,.fd=-1,.effect=-1,.dirty=1};
}

static int sample(Pad *pad)
{
    PanelState *s=&pad->state;
    uint8_t keys[(KEY_CNT+7)/8]={0};
    if (ioctl(pad->fd,EVIOCGKEY(sizeof(keys)),keys)<0) return -1;
    static const unsigned codes[]={BTN_TL,BTN_TR,0,0,0,0,BTN_A,BTN_B,BTN_X,BTN_Y,BTN_THUMBL,BTN_THUMBR,BTN_SELECT,BTN_START};
    for (unsigned i=0;i<PANEL_COUNT(codes);++i) s->down[i]=(keys[codes[i]/8]>>(codes[i]%8))&1;
    int x,y;
    int *axes[]={&s->lx,&s->ly,&s->rx,&s->ry,&s->lt,&s->rt,&x,&y};
    static const int ids[]={ABS_X,ABS_Y,ABS_RX,ABS_RY,ABS_Z,ABS_RZ,ABS_HAT0X,ABS_HAT0Y};
    for (unsigned i=0;i<PANEL_COUNT(ids);++i) {
        struct input_absinfo a;
        if (ioctl(pad->fd,EVIOCGABS(ids[i]),&a)<0) return -1;
        *axes[i]=a.value;
        if (ids[i]==ABS_Z) s->limit=a.maximum;
    }
    s->ly=-s->ly;s->ry=-s->ry;
    s->down[2]=y<0;s->down[3]=y>0;
    s->down[4]=x<0;s->down[5]=x>0;
    s->online=1;
    s->source=L"EVDEV";
    pad->dirty=1;
    return s->limit>0?0:-1;
}

static void discover(void)
{
    glob_t paths={0};
    if (glob("/sys/class/input/event*/device/phys",0,NULL,&paths)==0)
        for (size_t i=0;i<paths.gl_pathc;++i) {
            FILE *file=fopen(paths.gl_pathv[i],"r");
            if (!file) continue;
            unsigned slot,event;
            int match=fscanf(file,"appsandbox/gamepad%u",&slot);
            fclose(file);
            if (match!=1 || slot>=INPUT_PAD_SLOTS || pads[slot].fd>=0 ||
                sscanf(paths.gl_pathv[i],"/sys/class/input/event%u/",&event)!=1) continue;
            char path[64],phys[64]={0},expected[64];
            snprintf(path,sizeof(path),"/dev/input/event%u",event);
            snprintf(expected,sizeof(expected),"appsandbox/gamepad%u",slot);
            int fd=open(path,O_RDWR|O_NONBLOCK|O_CLOEXEC);
            if (fd<0) fd=open(path,O_RDONLY|O_NONBLOCK|O_CLOEXEC);
            if (fd<0) continue;
            if (ioctl(fd,EVIOCGPHYS(sizeof(phys)),phys)<0 || strcmp(phys,expected)) { close(fd);continue; }
            Pad *pad=&pads[slot];
            pad->fd=fd;
            if (sample(pad)<0) { disconnect_pad(pad);continue; }
            if (!pad->window) open_window(pad);
        }
    globfree(&paths);
}

static void read_pad(Pad *pad)
{
    struct input_event events[64];
    ssize_t bytes=read(pad->fd,events,sizeof(events));
    if (bytes<0 && (errno==EINTR || errno==EAGAIN)) return;
    if (bytes<=0) { disconnect_pad(pad);return; }
    int changed=0;
    for (size_t i=0;i<(size_t)bytes/sizeof(*events);++i) {
        struct input_event *e=&events[i];
        if (e->type==EV_SYN && e->code==SYN_DROPPED) pad->dropped=1;
        if (e->type==EV_SYN && e->code==SYN_REPORT) {
            pad->dropped=0;
            ++pad->state.packet;
            changed=1;
        } else if (!pad->dropped && e->type==EV_KEY && e->value==1) {
            if (e->code==BTN_MODE) ++pad->guide;
            if (e->code==KEY_RECORD) ++pad->share;
        }
    }
    if (changed && sample(pad)<0) disconnect_pad(pad);
}

static xcb_atom_t atom(const char *name)
{
    xcb_intern_atom_reply_t *r=xcb_intern_atom_reply(display,xcb_intern_atom(display,0,strlen(name),name),NULL);
    if (!r) return XCB_NONE;
    xcb_atom_t id=r->atom;
    free(r);
    return id;
}

static Font load_font(const char *name,int width,int height)
{
    Font f={xcb_generate_id(display),width,height};
    xcb_generic_error_t *err=xcb_request_check(display,xcb_open_font_checked(display,f.id,strlen(name),name));
    if (err) {
        free(err);
        f.width=6;f.height=13;
        xcb_open_font(display,f.id,5,"fixed");
    }
    return f;
}

static void handle_event(xcb_generic_event_t *event)
{
    unsigned type=event->response_type&127;
    for (unsigned i=0;i<INPUT_PAD_SLOTS;++i) {
        Pad *pad=&pads[i];
        if (!pad->window) continue;
        if (type==XCB_EXPOSE && ((xcb_expose_event_t *)event)->window==pad->window)
            pad->dirty=1;
        if (type==XCB_CLIENT_MESSAGE) {
            xcb_client_message_event_t *e=(void *)event;
            if (e->window==pad->window && e->type==protocols && e->data.data32[0]==delete_window) {
                xcb_destroy_window(display,pad->window);
                pad->window=0;
                if (pad->effect>=0) {
                    ioctl(pad->fd,EVIOCRMFF,pad->effect);
                    pad->effect=-1;
                }
            }
        }
        if (type==XCB_BUTTON_PRESS) {
            xcb_button_press_event_t *e=(void *)event;
            if (e->event!=pad->window || e->detail!=1 || e->event_y<395 || e->event_y>=431) continue;
            for (int m=0;m<3;++m)
                if (e->event_x>=371+m*132 && e->event_x<492+m*132) pulse(pad,m);
        }
    }
}

int main(void)
{
    display=xcb_connect(NULL,NULL);
    if (xcb_connection_has_error(display)) { xcb_disconnect(display);return 1; }
    screen=xcb_setup_roots_iterator(xcb_get_setup(display)).data;
    protocols=atom("WM_PROTOCOLS");
    delete_window=atom("WM_DELETE_WINDOW");
    normal=mono=load_font("8x13",8,13);
    bold=load_font("9x15bold",9,15);
    large=load_font("10x20",10,20);
    canvas=xcb_generate_id(display);
    gc=xcb_generate_id(display);
    xcb_create_pixmap(display,screen->root_depth,canvas,screen->root,WIDTH,HEIGHT);
    xcb_create_gc(display,gc,canvas,XCB_GC_GRAPHICS_EXPOSURES,(uint32_t[]){0});
    for (unsigned i=0;i<INPUT_PAD_SLOTS;++i) pads[i].fd=pads[i].effect=-1;
    open_window(&pads[0]);
    uint64_t next_scan=0,next_frame=0;
    while (!xcb_connection_has_error(display)) {
        xcb_generic_event_t *event;
        while ((event=xcb_poll_for_event(display))!=NULL) {
            handle_event(event);
            free(event);
        }
        uint64_t now=now_ms();
        if (now>=next_scan) { discover();next_scan=now+200; }
        struct pollfd fds[INPUT_PAD_SLOTS+1]={{.fd=xcb_get_file_descriptor(display),.events=POLLIN}};
        int windows=0,painted=0;
        uint64_t wake=next_scan;
        for (unsigned i=0;i<INPUT_PAD_SLOTS;++i) {
            Pad *pad=&pads[i];
            fds[i+1]=(struct pollfd){.fd=pad->fd,.events=POLLIN};
            if (!pad->window) continue;
            ++windows;
            if (pad->state.vibrating) {
                if (now>=pad->stop) { pad->state.vibrating=0;pad->dirty=1; }
                else if (pad->stop<wake) wake=pad->stop;
            }
            if (pad->dirty) {
                if (now>=next_frame) { paint(pad);painted=1; }
                else if (next_frame<wake) wake=next_frame;
            }
        }
        if (!windows) break;
        if (painted) next_frame=now+16;
        xcb_flush(display);
        if (poll(fds,PANEL_COUNT(fds),(int)(wake-now))<0) {
            if (errno==EINTR) continue;
            break;
        }
        for (unsigned i=0;i<INPUT_PAD_SLOTS;++i)
            if (fds[i+1].revents) read_pad(&pads[i]);
    }
    for (unsigned i=0;i<INPUT_PAD_SLOTS;++i) disconnect_pad(&pads[i]);
    xcb_disconnect(display);
    return 0;
}
