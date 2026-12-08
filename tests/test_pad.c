#define _GNU_SOURCE
#include <assert.h>
#include <unistd.h>
/* The pad code alone: the guest callbacks it lists (the rest of the runtime) are left unresolved at the link
 * (Linux: -Wl,--unresolved-symbols=ignore-all, build.sh; MinGW clang: -Wl,--Xlink=-force:unresolved). */
#include "../src/runtime_pad.c"

static int capture;
static int rumble_calls;
static uint16_t rumble_low, rumble_high;
int bbgpu_overlay_captures_input(void) { return capture; }
void bbgpu_mouse_configure(int look) { (void)look; }
void bbgpu_overlay_key_configure(int slot, int kind, int code) { (void)slot; (void)kind; (void)code; }
void bbgpu_share_key_configure(int slot, int kind, int code) { (void)slot; (void)kind; (void)code; }
void bbgpu_mouse_rate(double window_s, float *rate_x, float *rate_y) { (void)window_s; *rate_x=*rate_y=0.0f; }
int runtime_mouselook_enabled(void) { return 1; }
unsigned runtime_mouselook_calls(void) { return 0; }
void runtime_mouselook_pause(int paused) { (void)paused; }
void runtime_mouselook_trace_pad(int direct, float stick_x, float stick_y) { (void)direct; (void)stick_x; (void)stick_y; }
int bbgpu_mouse_sample(float *dx, float *dy, uint32_t *buttons, int *wheel) {
    *dx=*dy=0; *buttons=0; *wheel=0;
    return 0;
}
int bbgpu_camera_yaw(float *yaw_degrees, double *age_seconds) { (void)yaw_degrees; (void)age_seconds; return 0; }
int bbgpu_gyro_aim(void) { return 0; }
void bbgpu_prompts_controller(int device) { (void)device; }
void bbgpu_menu_state(int open) { (void)open; }
void bbgpu_game_menu_cursor(int open) { (void)open; }
void bbgpu_controls_hint(int show, int hot, float x, float y, float w, float h) { (void)show; (void)hot; (void)x; (void)y; (void)w; (void)h; }
void bbgpu_jetski_state(int on) { (void)on; }
int bbgpu_atlas_recent(int ms) { (void)ms; return 0; }
void bbgpu_open_controls(void) {}
int bbgpu_controls_changed(void) { return 0; }
int bbgpu_input_mode(void) { return 0; }
uint32_t bbgpu_active_gamepad(void) { return 0; }
int bbgpu_stick_side_recent(int ms) { (void)ms; return 0; }
void bbgpu_menu_cursor(int open) { (void)open; }
int runtime_menumouse_active(void) { return 0; }
uint32_t runtime_menumouse_buttons(const bool *keys, uint32_t mouse, int wheel, int scripted, float sx, float sy) {
    (void)keys; (void)mouse; (void)wheel; (void)scripted; (void)sx; (void)sy;
    return 0;
}
/* The rest of the runtime and the renderer, as the pad code calls them (not part of this test). */
void bbgpu_input_sample(void) {}
void bbgpu_note_guest_free(uintptr_t address, uint64_t size) { (void)address; (void)size; }
int bbgpu_pad_background(void) { return 1; }
int bbgpu_take_back_request(void) { return 0; }
void bbgpu_thumbnail_pause(void) {}
int bbgpu_window_enter_swallowed(void) { return 0; }
int bbgpu_window_foreground(void) { return 1; }
static int bench_hold, start_hold;
int bbport_bench_pad(uint8_t *right_x, uint8_t *right_y) { (void)right_x; (void)right_y; return bench_hold; }
int bbport_start_holds_input(void) { return start_hold; }
int runtime_code_swap16(void *at, uint16_t expect, uint16_t value) { (void)at; (void)expect; (void)value; return 0; }
static unsigned resumes;
unsigned runtime_freeze_resume_count(void) { return resumes; }
uint64_t runtime_guest_monotonic_us(void) { return 0; }
uintptr_t runtime_image_base(void) { return 0; }
int runtime_image_ready(void) { return 0; }
size_t runtime_image_size(void) { return 0; }
void runtime_wait_print(double now) { (void)now; }
#define STUB_CB(n) void __attribute__((ms_abi)) n(uint64_t rdi, uint64_t rsi, uint64_t image, uint64_t r14, const uint64_t *regs)     { (void)rdi; (void)rsi; (void)image; (void)r14; (void)regs; }
STUB_CB(runtime_u2_sniper_animate_100)
STUB_CB(runtime_u2_sniper_animate_102)
STUB_CB(runtime_u2_sniper_gate_off_100)
STUB_CB(runtime_u2_sniper_gate_off_102)
STUB_CB(runtime_u2_sniper_gate_on_100)
STUB_CB(runtime_u2_sniper_gate_on_102)
STUB_CB(runtime_u2_sniper_kill_player)
STUB_CB(runtime_u2_sniper_spawn_100)
STUB_CB(runtime_u2_sniper_spawn_102)
STUB_CB(runtime_u3_camera_additive_100)
STUB_CB(runtime_u3_camera_additive_102)
uintptr_t runtime_lookup(const RuntimeExport *table, size_t count, const char *name) {
    (void)table; (void)count; (void)name;
    return 0;
}

static bool SDLCALL rumble(void *userdata, Uint16 low, Uint16 high) {
    (void)userdata;
    ++rumble_calls;
    rumble_low=low;
    rumble_high=high;
    return true;
}

static void set_env(const char *name, const char *value) {
#ifdef _WIN32
    assert(_putenv_s(name,value)==0);
#else
    assert(setenv(name,value,1)==0);
#endif
}

static void inject(const char *path, const char *tokens) {
    FILE *f=fopen(path,"w");
    assert(f);
    fputs(tokens,f);
    fclose(f);
    usleep(25000);
}

int main(void) {
    char path[]="bbport-pad-test-XXXXXX";
    int fd=mkstemp(path);
    assert(fd>=0);
    close(fd);
    char config[]="bbport-input-test-XXXXXX";
    fd=mkstemp(config);
    assert(fd>=0);
    close(fd);
    inject(config,"pad_vibration=0\npad_vibration_strength=50\n");
    set_env("BB_PAD_FILE",path);
    set_env("BB_PAD_HOST","1");
    set_env("BB_INPUT_CONFIG",config);
    set_env("BB_PAD_THREAD","0"); /* (each read updates the controller itself: the test's virtual pad is seen at once) */
    set_env("SDL_VIDEODRIVER","dummy");
    /* Only the virtual test controller is a gamepad, whatever is plugged in. */
    SDL_SetHint(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT,"0x1d50/0x6189");
    assert(SDL_Init(SDL_INIT_VIDEO|SDL_INIT_GAMEPAD));
    assert(pad_init()==0 && pad_open(1,0,0,NULL)==1);
    PadData data;
    inject(path,"cross l3 touchpad_left");
    assert(pad_read_state(1,&data)==0);
    assert(input.pad_vibration==0);
    assert(input.pad_vibration_strength==50);
    assert((data.buttons & (BTN_CROSS|BTN_L3|BTN_TOUCHPAD))==(BTN_CROSS|BTN_L3|BTN_TOUCHPAD));
    assert(data.touch_count==1 && data.touches[0].x==480 && data.touches[0].y==471);
    inject(path,"touchpad_right");
    assert(pad_read_state(1,&data)==0 && data.touch_count==1 && data.touches[0].x==1440);
    inject(path,"");
    assert(pad_read_state(1,&data)==0 && data.buttons==0 && data.touch_count==0);
    /* Two edits of the same size within a second (whole-second mtimes on Windows): the second is read too (M4). */
    inject(path,"l1");
    assert(pad_read_state(1,&data)==0 && (data.buttons & (BTN_L1|BTN_R1))==BTN_L1);
    inject(path,"r1");
    assert(pad_read_state(1,&data)==0 && (data.buttons & (BTN_L1|BTN_R1))==BTN_R1);
    inject(path,"");
    assert(pad_read_state(1,&data)==0 && data.buttons==0);
    /* A start hold (straight into play): nothing reaches the game, L2 does not count as aiming (m3), and a button
       still held when it ends stays hidden until released (m2). */
    start_hold=1;
    inject(path,"cross l2");
    assert(pad_read_state(1,&data)==0 && data.buttons==0 && !runtime_pad_aim_held());
    start_hold=0;
    assert(pad_read_state(1,&data)==0 && data.buttons==0 && !runtime_pad_aim_held());
    inject(path,"");
    assert(pad_read_state(1,&data)==0 && data.buttons==0);
    inject(path,"cross l2");
    assert(pad_read_state(1,&data)==0 && (data.buttons & (BTN_CROSS|BTN_L2))==(BTN_CROSS|BTN_L2) && runtime_pad_aim_held());
    inject(path,"");
    assert(pad_read_state(1,&data)==0 && data.buttons==0);
    /* After a freeze (the menu's pause): what is held stays hidden until released (fix/review-menupause, H1). */
    inject(path,"circle");
    ++resumes;
    assert(pad_read_state(1,&data)==0 && data.buttons==0);
    inject(path,"");
    assert(pad_read_state(1,&data)==0 && data.buttons==0);
    (void)bench_hold;

    /* Rotate keys (scripted as rot_ccw / rot_cw): the left stick circles at full deflection, a quarter
     * turn well inside the games' 0.31 s window, counter-clockwise first to the left. */
    for (int dir=-1; dir<=1; dir+=2) {
        inject(path,dir<0 ? "rot_ccw" : "rot_cw");
        int min_x=255, max_x=0, min_y=255, max_y=0, first_x=128;
        uint64_t quarter_us[4]={0,0,0,0}, last_q=0;
        for (int i=0;i<150;++i) {
            assert(pad_read_state(1,&data)==0);
            if (i==3) first_x=data.left_x;
            const int x=data.left_x, y=data.left_y;
            if (x<min_x) min_x=x;
            if (x>max_x) max_x=x;
            if (y<min_y) min_y=y;
            if (y>max_y) max_y=y;
            const int q=y<20 ? 0 : x>235 ? 1 : y>235 ? 2 : x<20 ? 3 : -1; /* up right down left */
            if (q>=0) {
                if (quarter_us[q]==0 || data.timestamp-quarter_us[q]>200000) {
                    if (last_q) assert(data.timestamp-last_q<312500);
                    last_q=data.timestamp;
                }
                quarter_us[q]=data.timestamp;
            }
            usleep(10000);
        }
        assert(min_x<=4 && max_x>=251 && min_y<=4 && max_y>=251);
        assert(dir<0 ? first_x<128 : first_x>128);
        assert(quarter_us[0] && quarter_us[1] && quarter_us[2] && quarter_us[3]);
    }
    inject(path,"");
    assert(pad_read_state(1,&data)==0 && data.left_x==128 && data.left_y==128);
    /* The real keys: T held (default rotate_cw), the left stick circles; W alone is still plain
     * forward, and R (rotate_ccw) turns the other way. */
    {
        bool *keys=(bool *)SDL_GetKeyboardState(NULL);
        assert(keys);
        keys[SDL_SCANCODE_W]=true;
        assert(pad_read_state(1,&data)==0 && data.left_x==128 && data.left_y==0);
        keys[SDL_SCANCODE_W]=false;
        /* Left Ctrl (walk) held: W pushes the stick 45% forward, W+D the same length diagonally. */
        keys[SDL_SCANCODE_LCTRL]=keys[SDL_SCANCODE_W]=true;
        assert(pad_read_state(1,&data)==0 && data.left_x==128 && data.left_y==70);
        keys[SDL_SCANCODE_D]=true;
        assert(pad_read_state(1,&data)==0 && data.left_x==168 && data.left_y==87);
        keys[SDL_SCANCODE_LCTRL]=keys[SDL_SCANCODE_W]=keys[SDL_SCANCODE_D]=false;
        for (int dir=-1; dir<=1; dir+=2) {
            keys[dir<0 ? SDL_SCANCODE_R : SDL_SCANCODE_T]=true;
            int min_x=255, max_x=0, min_y=255, max_y=0, first_x=128;
            for (int i=0;i<150;++i) {
                assert(pad_read_state(1,&data)==0);
                if (i==3) first_x=data.left_x;
                if (data.left_x<min_x) min_x=data.left_x;
                if (data.left_x>max_x) max_x=data.left_x;
                if (data.left_y<min_y) min_y=data.left_y;
                if (data.left_y>max_y) max_y=data.left_y;
                usleep(10000);
            }
            keys[SDL_SCANCODE_R]=keys[SDL_SCANCODE_T]=false;
            assert(min_x<=4 && max_x>=251 && min_y<=4 && max_y>=251);
            assert(dir<0 ? first_x<128 : first_x>128);
        }
        assert(pad_read_state(1,&data)==0 && data.left_x==128 && data.left_y==128);
    }

    SDL_VirtualJoystickTouchpadDesc touch={.nfingers=2};
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type=SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.naxes=SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons=SDL_GAMEPAD_BUTTON_COUNT;
    desc.button_mask=(1u<<SDL_GAMEPAD_BUTTON_COUNT)-1;
    desc.axis_mask=(1u<<SDL_GAMEPAD_AXIS_COUNT)-1;
    desc.name="bbport test controller";
    desc.vendor_id=0x1d50;
    desc.product_id=0x6189;
    desc.ntouchpads=1;
    desc.touchpads=&touch;
    desc.Rumble=rumble;
    SDL_JoystickID id=SDL_AttachVirtualJoystick(&desc);
    assert(id!=0);
    SDL_Joystick *joystick=SDL_OpenJoystick(id);
    assert(joystick);
    assert(SDL_SetJoystickVirtualTouchpad(joystick,0,0,true,0.75f,0.5f,1.0f));
    assert(SDL_SetJoystickVirtualTouchpad(joystick,0,1,true,0.25f,1.0f,1.0f));
    assert(SDL_SetJoystickVirtualButton(joystick,SDL_GAMEPAD_BUTTON_TOUCHPAD,true));
    SDL_UpdateJoysticks();
    SDL_UpdateGamepads();
    assert(pad_read_state(1,&data)==0);
    assert(gamepad && data.touch_count==2 && (data.buttons & BTN_TOUCHPAD));
    const uint8_t vibration[]={64,192};
    assert(pad_vibration(1,vibration)==0 && rumble_calls==0);
    input.pad_vibration=1;
    assert(pad_vibration(1,vibration)==0 && rumble_calls==1);
    assert(rumble_low==(64*257+1)/2 && rumble_high==(192*257+1)/2);
    input.pad_vibration_strength=100;
    assert(pad_vibration(1,vibration)==0 && rumble_calls==2);
    assert(rumble_low==64*257 && rumble_high==192*257);
    assert(data.touches[0].x==1439 && data.touches[0].y==471 && data.touches[0].id==0);
    assert(data.touches[1].x==480 && data.touches[1].y==942 && data.touches[1].id==1);
    capture=1;
    assert(pad_read_state(1,&data)==0 && data.touch_count==0 && data.buttons==0);
    capture=0;
    assert(SDL_SetJoystickVirtualTouchpad(joystick,0,0,false,0,0,0));
    assert(SDL_SetJoystickVirtualTouchpad(joystick,0,1,false,0,0,0));
    SDL_UpdateJoysticks();
    SDL_UpdateGamepads();
    assert(pad_read_state(1,&data)==0 && data.touch_count==1 && data.touches[0].x==480);
    SDL_CloseJoystick(joystick);
    if (gamepad) SDL_CloseGamepad(gamepad);
    gamepad=NULL;
    assert(SDL_DetachVirtualJoystick(id));
    SDL_Quit();
    unlink(path);
    unlink(config);
    puts("PASS: pad ABI, debug camera chord, left/right clicks, rotate and walk keys, SDL touch, vibration controls, overlay capture");
}
