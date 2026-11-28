/* The control channel (control.h). */
#include "pc/compat/fs.h"
#include "control.h"
#include "control_net.h"
#include "control_protocol.h"
#include "recorder.h"
#include "pc/guest/image.h"
#include "pc/guest/state.h"
#include "symbols.h"
#include "pc/platform/platform.h"
#include "pc/platform/title_jump.h"
#include "pc/platform/menu.h"
#include "pc/platform/settings.h"
#include "pc/sdk/display.h"
#include "pc/tower/tower.h"
#include <png.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The scratchpad through the port's view (image.h): something else may
 * hold the retail 0x1F800000 (an Android app's Java heap). */
#define SCRATCHPAD MEMORIES_GUEST_SCRATCHPAD
#define MODE_BYTE 0x8009B26Cu /* D_8009B26C, main_mode_state.h: the active mode and its flags */
#define WAIT_MS 10            /* how long a blocked wait sleeps before it pumps the window again */

static enum { UNREAD, OFF, ON } channel;
static int attached;      /* a client is connected */
static int running;       /* a `step` is being run */
static unsigned target;   /* the VBlank count it runs to */
static int owed;          /* the "ok" of a `step` or a `load`, sent at the next stop */
static int send_failed;
static volatile uint16_t pads[2];
static volatile int pad2_set;
static volatile int pointer_set, pointer_x, pointer_y;   /* `pointer`: picture coordinates */
static volatile unsigned pointer_buttons;
static ControlLines lines;
static char line[CONTROL_LINE_MAX + 1];
static int line_held;     /* `line` is a command that waits for the game to run again (serve_paused) */
static int long_owed;     /* "line too long" errors owed behind a step or a load still in flight (serve_paused) */
static uint8_t data[CONTROL_DATA_MAX];
static char reply[2 * CONTROL_DATA_MAX + 64];

static int send_idle(void)
{
    Platform_ControlIdle();
    Platform_PumpEvents();
    return !Platform_ShouldQuit();
}

uint16_t Control_Pad(int port) { return pads[port & 1]; }
int Control_PadConnected(int port) { return port == 1 && pad2_set; }
static volatile int wheel_pending;
int Control_PointerWheel(void)
{
    int notches = wheel_pending;
    wheel_pending = 0;
    return notches;
}
static volatile int text_keys[32];
static volatile int text_key_head, text_key_count;
int Control_TextKey(void)
{
    int key;
    if (text_key_count <= 0) return 0;
    key = text_keys[text_key_head];
    text_key_head = (text_key_head + 1) % 32;
    text_key_count--;
    return key;
}
int Control_Pointer(int *x, int *y, unsigned *buttons)
{
    if (!pointer_set) return 0;
    *x = pointer_x;
    *y = pointer_y;
    *buttons = pointer_buttons;
    return 1;
}

/* One reply line, in one piece (`text` is `reply` or a short literal). */
static void send_line(const char *text)
{
    size_t length = strlen(text);
    if (text != reply) memcpy(reply, text, length);
    reply[length] = '\n';
    if (ControlNet_Send(reply, length + 1, send_idle)) {
        send_failed = 1;
        ControlNet_Drop(); /* next_line discards pending commands and detaches */
    }
}

static void send_error(const char *message)
{
    snprintf(reply, sizeof(reply), "err %s", message);
    send_line(reply);
}

/* "ok frame F vblank V": where the game has stopped. */
static void send_stopped(void)
{
    snprintf(reply, sizeof(reply), "ok frame %u vblank %u", Memories_PresentedFrames(), Platform_VBlankCount());
    send_line(reply);
}

static void attach(void)
{
    attached = 1;
    running = owed = 0;
    Platform_ControlAttach(1); /* the watchdog is off from now on, not before a client exists */
    fprintf(stderr, "memories-pc: control: a client is attached at frame %u\n", Memories_PresentedFrames());
}

static void detach(const char *why)
{
    ControlNet_Drop();
    attached = running = owed = line_held = long_owed = 0;
    send_failed = pad2_set = 0;
    lines.used = lines.dropping = 0;
    pads[0] = pads[1] = 0; /* nothing held by a client that has gone */
    pointer_set = 0;       /* nor a pointer: the real mouse is the mouse again */
    Platform_ControlAttach(0);
    fprintf(stderr, "memories-pc: control: %s at frame %u\n", why, Memories_PresentedFrames());
}

/* The window's notice while the game waits for its first client: "Play\n * now" ends the wait. */
static int play_now;
static void wait_answered(int button, int *quit)
{
    (void)button;
    (void)quit;
    play_now = 1;
}

/* The first client, for MEMORIES_CONTROL_WAIT seconds (10 unset, a negative
 * number for as long as it takes, 0 not at all): a run is the client's from
 * its first frame. Past the time the game goes on by itself, as when a
 * client has left, and a client may attach later. In a window the wait says
 * so in a notice, which (or closing the window) ends it: the window is
 * given a still of the display area to draw it over (Memories_ShowStill),
 * and the clock stands paused meanwhile, so that the backend's pumps
 * repaint the menu and the notice with no game frame. */
static void wait_first(unsigned port)
{
    static const char *const buttons[] = {"Play now"};
    const char *setting = getenv("MEMORIES_CONTROL_WAIT");
    long seconds = setting && *setting ? strtol(setting, NULL, 10) : 10;
    long waited = 0;
    int rate = Platform_ClockRate(), confirm = Settings_Get(SET_CONFIRM_QUIT);
    char text[200];
    if (!seconds) return;
    if (seconds > 0) {
        snprintf(text, sizeof(text), "Waiting %ld s for a control client on 127.0.0.1:%u (MEMORIES_CONTROL is set).",
                 seconds, port);
    } else {
        snprintf(text, sizeof(text), "Waiting for a control client on 127.0.0.1:%u (MEMORIES_CONTROL is set).", port);
    }
    fprintf(stderr, "memories-pc: control: %s\n", text);
    play_now = 0;
    Menu_ShowNotice("Control channel", text, buttons, 1, 0, wait_answered);
    Platform_SetClockRate(0);
    Platform_ControlHold(1);
    /* Nothing is played yet: closing the window (or Esc) quits at once. */
    Settings_Set(SET_CONFIRM_QUIT, 0);
    for (;;) {
        if (ControlNet_Accept(WAIT_MS)) {
            attach();
            break;
        }
        /* Before its first frame the window has no picture to draw the
         * notice over: it gets the display area as it stands (black at
         * boot), twice a second (once was too early, before the window was
         * up), and the paused clock's pumps repaint the menu and notice. */
        if (waited % 500 == 0) Memories_ShowStill();
        waited += WAIT_MS;
        Platform_ControlIdle();
        Platform_PumpEvents();
        if (Platform_ShouldQuit()) break;
        if (play_now || (seconds > 0 && waited >= seconds * 1000)) {
            fprintf(stderr, "memories-pc: control: no client %s; the game goes on, and a client may attach "
                            "later\n", play_now ? "(Play now)" : "in time");
            break;
        }
    }
    if (!play_now && Menu_NoticeShown()) Menu_CloseNotice();
    Settings_Set(SET_CONFIRM_QUIT, confirm);
    Platform_SetClockRate(rate);
    Platform_ControlHold(0);
}

static void serve_paused(void);

static void start(void)
{
    const char *port = getenv("MEMORIES_CONTROL");
    unsigned bound;
    char *end;
    unsigned long number;
    channel = OFF;
    if (!port || !*port) return;
    number = strtoul(port, &end, 10);
    if (*end || number > 65535) {
        fprintf(stderr, "memories-pc: control: MEMORIES_CONTROL=%s is not a port number\n", port);
        return;
    }
    if (ControlNet_Listen((unsigned)number, &bound)) return;
    channel = ON;
    fprintf(stderr, "memories-pc: control: listening on 127.0.0.1:%u\n", bound);
    wait_first(bound);
    Platform_OnPaused(serve_paused); /* from the first VSync(0) on, with the channel up */
}

/* The guest bytes [address, address + length) in this process, or NULL. */
static uint8_t *guest(uint32_t address, uint32_t length, int *ram)
{
    int scratchpad;
    uint32_t offset;
    if (ControlProtocol_GuestRange(address, length, &scratchpad, &offset)) return NULL;
    *ram = !scratchpad;
    return (uint8_t *)(uintptr_t)((scratchpad ? SCRATCHPAD : MEMORIES_GUEST_RAM) + offset);
}

/* The bytes of `command`'s game variable, @NAME[+OFF] (control_protocol.h):
 * NAME is looked up in the build's own table, so the address is where this
 * process keeps the variable (the game's small data is not at its retail
 * address). NULL with the reason in `error`; the extent is checked, so a read
 * never goes on into the next variable. */
static uint8_t *variable(const ControlCommand *command, int write, char *error, size_t size)
{
    uintptr_t address, extent;
    int read_only = 0;
    int found = Symbols_FindVariable(command->symbol, &address, &extent, &read_only);
    if (found == 1) {   /* the client reads the address from here: yfm_control.Game.locate */
        snprintf(error, size, "%.60s is pinned at retail address %08x: peek and poke it there",
                 command->symbol, (unsigned)address);
        return NULL;
    }
    if (found) {
        snprintf(error, size, found == -2 ? "no variable table in this build (symbols/<id>.vars.txt), so %.60s "
                                            "cannot be found" : "no variable %.60s in this build",
                 command->symbol);
        return NULL;
    }
    if (write && read_only) {   /* a write would fault: the page is read-only */
        snprintf(error, size, "%.60s is read-only (a constant of the build): it can be read, not written",
                 command->symbol);
        return NULL;
    }
    if (!extent || (uint64_t)command->offset + command->length > extent) {
        snprintf(error, size, "%.60s+%x and %u bytes is %s", command->symbol, (unsigned)command->offset,
                 (unsigned)command->length, extent ? "past its end" : "of unknown extent");
        if (extent) snprintf(error + strlen(error), size - strlen(error), " (%u bytes)", (unsigned)extent);
        return NULL;
    }
    return (uint8_t *)address + command->offset;
}

/* The presented picture: Memories_DumpFrame's PPM, as PNG unless the path
 * asks for PPM (its own .ppm.partial first, beside the PNG). */
static int shot(const char *path)
{
    char ppm[1100];
    size_t length = strlen(path);
    FILE *file;
    int width, height, ok = 0;
    if (length >= 4 && (!strcmp(path + length - 4, ".ppm") || !strcmp(path + length - 4, ".PPM"))) {
        remove(path);
        Memories_DumpFrame(path, 0);
        file = fopen(path, "rb");
        if (file) fclose(file);
        return file ? 0 : -1;
    }
    if ((size_t)snprintf(ppm, sizeof(ppm), "%s.ppm.partial", path) >= sizeof(ppm)) return -1;
    Memories_DumpFrame(ppm, 0);
    file = fopen(ppm, "rb");
    if (!file) return -1;
    if (fscanf(file, "P6 %d %d 255", &width, &height) == 2 && fgetc(file) != EOF && width > 0 && height > 0 &&
        width <= 16384 && height <= 16384) {
        size_t size = (size_t)width * (size_t)height * 3;
        unsigned char *pixels = malloc(size);
        if (pixels && fread(pixels, 1, size, file) == size) {
            png_image image;
            FILE *out = fopen(path, "wb");
            memset(&image, 0, sizeof(image));
            image.version = PNG_IMAGE_VERSION;
            image.width = (png_uint_32)width;
            image.height = (png_uint_32)height;
            image.format = PNG_FORMAT_RGB;
            ok = out && png_image_write_to_stdio(&image, out, 0, pixels, 0, NULL);
            if (out && fclose(out)) ok = 0;
        }
        free(pixels);
    }
    fclose(file);
    remove(ppm);
    return ok ? 0 : -1;
}

/* The poke's bytes into guest memory or a game variable; -1 outside them,
 * with the reason in `error`. */
static int poke(const ControlCommand *command, char *error, size_t error_size)
{
    uint8_t *at;
    int ram = 0;
    if (command->symbol) {
        if (!(at = variable(command, 1, error, error_size))) return -1;
        memcpy(at, data, command->length);
        return 0;
    }
    if (!(at = guest(command->address, command->length, &ram))) {
        snprintf(error, error_size, "outside guest RAM and the scratchpad");
        return -1;
    }
    memcpy(at, data, command->length);
    if (ram && command->length) Memories_GuestWritten(at, command->length); /* a module's identifier, perhaps */
    return 0;
}

/* The jump asked for, checked as Debug > Jump to checks it: -1 with why. */
static int jump(const ControlCommand *command, char *error, size_t size)
{
    int target = TitleJump_TargetByName(command->path);
    if (target < 0) {
        snprintf(error, size, "no such screen (title, debug, duel, free_duel, build_deck, library, password, map, "
                              "credits, options)");
        return -1;
    }
    return TitleJump_RequestTo(target, command->opponent, command->deck, error, size) ? -1 : 0;
}

int Control_Apply(char *text)
{
    ControlCommand command;
    char error[160];
    if (ControlProtocol_Parse(text, &command, data, error, sizeof(error))) return -1;
    if (command.kind == CONTROL_POKE) return poke(&command, error, sizeof(error));
    if (command.kind == CONTROL_JUMP) return jump(&command, error, sizeof(error));
    return -1;
}

/* One command. 1 when the game is to run (step, quit), 0 to read the next. */
static int handle(char *text)
{
    ControlCommand command;
    char error[160];
    /* A poke or a jump changes what the game does next, and the pads alone
     * would not bring it back: a recording keeps the line (recorder.h). The
     * parser cuts the line up, so it is copied first. */
    static char kept[CONTROL_LINE_MAX + 1];
    uint8_t *at;
    int ram;
    snprintf(kept, sizeof(kept), "%s", text);
    if (ControlProtocol_Parse(text, &command, data, error, sizeof(error))) {
        send_error(error);
        return 0;
    }
    switch (command.kind) {
    case CONTROL_STEP:
        if (!command.count) {
            send_stopped();
            return 0;
        }
        target = Platform_VBlankCount() + command.count;
        running = owed = 1;
        return 1;
    case CONTROL_PAD:
        pads[command.pad] = command.bits;
        if (command.pad == 1) pad2_set = 1;
        send_line("ok");
        return 0;
    case CONTROL_POINTER:
        pointer_x = command.pointer_x;
        pointer_y = command.pointer_y;
        pointer_buttons = command.pointer_buttons;
        pointer_set = !command.pointer_off;
        send_line("ok");
        return 0;
    case CONTROL_WHEEL:
        wheel_pending += command.pointer_x;
        send_line("ok");
        return 0;
    case CONTROL_KEY:
        if (text_key_count < 32) text_keys[(text_key_head + text_key_count++) % 32] = command.pointer_x;
        send_line("ok");
        return 0;
    case CONTROL_SHOT:
        if (shot(command.path)) {
            snprintf(error, sizeof(error), "could not write %.120s", command.path);
            send_error(error);
        } else {
            send_line("ok");
        }
        return 0;
    case CONTROL_HASH:
        snprintf(reply, sizeof(reply), "ok %016llx", Memories_VramHash());
        send_line(reply);
        return 0;
    case CONTROL_PEEK:
        if (command.symbol) at = variable(&command, 0, error, sizeof(error));
        else if (!(at = guest(command.address, command.length, &ram))) {
            snprintf(error, sizeof(error), "outside guest RAM and the scratchpad");
        }
        if (!at) {
            send_error(error);
            return 0;
        }
        memcpy(reply, "ok ", 3);
        ControlProtocol_Hex(at, command.length, reply + 3);
        send_line(reply);
        return 0;
    case CONTROL_POKE:
        if (poke(&command, error, sizeof(error))) {
            send_error(error);
            return 0;
        }
        Recorder_Command(kept);
        send_line("ok");
        return 0;
    case CONTROL_SAVE:
        switch (Memories_StateSaveHere(command.path)) {
        case 0: send_line("ok"); break;
        case -2: send_error("not at a state point (this VSync was called from native code); step and try again"); break;
        default: send_error("the state was not saved (the reason is in the log)"); break;
        }
        return 0;
    case CONTROL_LOAD:
        /* Does not return when the state loads: the game resumes in the
         * state's VSync caller and the "ok" goes out at the next point. */
        Recorder_HostAction("A control client's load");
        owed = 1;
        Platform_ControlHold(0);
        if (Memories_StateLoadHere(command.path, error, sizeof(error)) == -2) {
            snprintf(error, sizeof(error), "not at a state point (this VSync was called from native code); step and try again");
        }
        Platform_ControlHold(1);
        owed = 0;
        send_error(error);
        return 0;
    case CONTROL_INFO:
        snprintf(reply, sizeof(reply), "ok frame %u vblank %u mode %u build %08x jumps %u clock %s rate %d",
                 Memories_PresentedFrames(), Platform_VBlankCount(), (unsigned)*guest(MODE_BYTE, 1, &ram),
                 (unsigned)Memories_StateBuildId(), TitleJump_Count(), Platform_VirtualClock() ? "virtual" : "real",
                 Platform_ClockRate());
        send_line(reply);
        return 0;
    case CONTROL_PAUSE:
        Platform_SetClockRate(0);
        send_line("ok");
        return 0;
    case CONTROL_JUMP:
        /* Taken now, done by the game at its next point between two
         * screens' frames: the client waits for the mode it wants. */
        if (jump(&command, error, sizeof(error))) {
            send_error(error);
        } else {
            Recorder_Command(kept);
            send_line("ok");
        }
        return 0;
    case CONTROL_RECORD:
        if (!command.path) {
            if (Recorder_Stop()) {
                send_error("not recording");
            } else {
                /* The pack runs on a thread of its own; the reply waits for
                 * it (the game is held here anyway), so the "ok" still means
                 * the .yfmreplay is whole, as when it was packed here. When
                 * the wait runs out (a stuck disk) the recording is stopped
                 * all the same, and the client is told the file is not
                 * there yet, not that it is. */
                if (Recorder_FinishPacking()) send_line("ok");
                else send_error("recording stopped, but the replay is still being packed: the file appears when the pack ends");
            }
            return 0;
        }
        /* As a load: the start state is loaded at once, and the "ok" goes
         * out at the next point. */
        owed = 1;
        Platform_ControlHold(0);
        Recorder_Start(command.path, error, sizeof(error));
        Platform_ControlHold(1);
        owed = 0;
        send_error(error);
        return 0;
    case CONTROL_RECORD_BOOT:
        /* The game restarts and records from its first frame: no client
         * follows, so the "ok" goes out before. A restart, so a tower's duel
         * refuses it as it refuses a jump (the client is the one told). */
        if (Tower_Guard(TOWER_GUARD_JUMP, 0, error, sizeof(error))) {
            send_error(error);
            return 0;
        }
        if (Recorder_BootRequest(command.path, error, sizeof(error))) {
            send_error(error);
            return 0;
        }
        /* A successful restart never returns (execv, TerminateProcess), so no
         * reply can wait for its result: "err" before "ok" is out of reach,
         * and an "err" after the "ok" would be taken for the reply to the
         * client's next command. A restart that fails (Recorder_BootRestart
         * has taken the request back) detaches the client instead: it sees
         * EOF, as it does when the restart works, and finds out which by
         * connecting again. A game that is still here still listens (the
         * port was read at startup), and a game after a restart that worked
         * does not: Platform_RestartGame drops MEMORIES_CONTROL (unless
         * MEMORIES_RESTART_ENV names it again, as a scripted check may). A
         * restart that failed has changed the environment too (before execv
         * / CreateProcessW), so this game's MEMORIES_CONTROL may be gone
         * while its listener is not; recorder.c's end-of-replay rule reads
         * the variable, and is the one thing that then differs. Under the
         * Windows monitor the game ends before the restart is tried, and the
         * monitor takes the request back and tells the player if it fails. */
        send_line("ok");
        if (Recorder_BootRestart(error, sizeof(error))) {
            fprintf(stderr, "memories-pc: control: record_boot: %s\n", error);
            detach("record_boot could not restart the game");
            return 1; /* as quit: the client is gone, so the game runs on */
        }
        return 0;
    case CONTROL_QUIT:
        /* One reply per command, in the commands' order: a step or a load
         * still in flight (only a pause answers a quit before its reply,
         * serve_paused) is told it was cut short before the quit's own "ok",
         * or a client that pipelined them would read that "ok" as the
         * step's. */
        if (running || owed) send_error("the game quit before that command finished");
        while (long_owed) { /* the over-long lines that came before the quit */
            long_owed--;
            send_error("line too long");
        }
        send_line("ok");
        detach("the client asked to quit");
        Platform_RequestQuit(); /* VSync's own way out, right after this */
        return 1;
    }
    return 0;
}

/* The next line from the client: 1 a line, 0 when the game is closing, -1
 * when the client has gone. Waits, keeping the window alive. */
static int next_line(void)
{
    for (;;) {
        size_t room;
        char *at;
        long count;
        int got;
        if (send_failed) return -1;
        while (long_owed) { /* what serve_paused saw behind a step in flight, whose reply is out by now */
            long_owed--;
            send_error("line too long");
            if (send_failed) return -1;
        }
        if (line_held) { /* the command serve_paused left: first, as it came */
            line_held = 0;
            return 1;
        }
        got = ControlLines_Next(&lines, line);
        if (got > 0) return 1;
        if (got < 0) send_error("line too long");
        at = ControlLines_Room(&lines, &room);
        count = ControlNet_Receive(at, room, WAIT_MS);
        if (count < 0) return -1;
        if (count > 0) {
            ControlLines_Added(&lines, (size_t)count);
            continue;
        }
        Platform_PumpEvents();
        ControlNet_RefuseOthers("err busy: another client is attached\n");
        if (Platform_ShouldQuit()) return 0;
    }
}

void Control_Point(void)
{
    if (channel != ON) {
        if (channel == OFF) return;
        start();
        if (channel != ON) return;
    }
    /* A client that has gone mid-step: its pads are let go now, and the
     * game runs on by itself; seen before anyone new is turned away, so a
     * client reconnecting at once is taken, not told it is busy. */
    if (attached && running && (int)(Platform_VBlankCount() - target) < 0 && ControlNet_Gone()) {
        detach("the client left during a step; the game runs on");
    }
    if (!attached) {
        if (!ControlNet_Accept(0)) return;
        attach();
    }
    ControlNet_RefuseOthers("err busy: another client is attached\n");
    if (running && (int)(Platform_VBlankCount() - target) < 0) return;
    running = 0;
    if (owed) {
        owed = 0;
        send_stopped();
    }
    Platform_ControlHold(1);
    for (;;) {
        int got = next_line();
        if (got < 0) {
            detach("the client left; the game runs on");
            break;
        }
        if (!got || handle(line)) break;
    }
    Platform_ControlHold(0);
}

/* The channel while the game is paused (rate 0: a player's pause, or the end
 * of a replay's play in a window; platform.h, Platform_OnPaused). The game
 * waits there inside a frame, between two VBlanks and at no state point, so
 * Control_Point (end of VSync(0), the one place the state is whole) is not
 * reached, and a client's commands went unanswered for as long as the pause
 * lasted. What this does, and why it changes nothing the guest sees:
 *
 *  - It accepts a client, as Control_Point does, and refuses others. The
 *    client is attached from then on (the watchdog off; Platform_ControlAttach
 *    reads no clock and moves no VBlank), but the game is not held or run:
 *    the pause is still the player's, and the game goes on when they end it,
 *    to its next Control_Point, where everything below that waited is served
 *    in order.
 *  - It answers only commands that read the game and leave it alone: `info`,
 *    `step 0` (where the game stands), `peek` (what the guest holds now; at
 *    this point, not at a state point, so the bytes of a frame in progress),
 *    and `quit` (the one way out for a script, which Control_Point serves
 *    too: it asks the game to close, and the pause loop ends on it). A line
 *    that does not parse is answered too: "err" touches nothing.
 *  - Every other command is queued, as when the game is running: pad,
 *    pointer, wheel and key would reach the guest between VBlanks (and a
 *    recording takes them at its VBlank points), step, jump, poke, load,
 *    save, record and shot need a state point or run the game, and hash reads
 *    the picture the GPU has not finished. The queue is in order: the first
 *    command that waits holds back the ones behind it, so replies keep the
 *    order of the commands, which is all a client that waits for each reply
 *    sees (a pipelined `quit` behind a waiting `step` waits too).
 *  - A step in flight (`running`, or a reply `owed`) is the client's own and
 *    has no reply yet, so only `quit` is answered meanwhile, and it ends the
 *    step: the step's reply is an "err" (the game quit before it finished),
 *    then the quit's "ok" (handle), so the replies stay one per command, in
 *    order. A line over the size limit is a command too: seen behind a step in
 *    flight, its "err line too long" is owed (long_owed) and goes out after the
 *    step's reply, before whatever follows (handle's quit, or next_line when
 *    the game runs), as Control_Point, which reads nothing during a step,
 *    has always answered it.
 *  - A client that waits is still watched: while a command is held, what the
 *    client sends goes into the line buffer unparsed (it is read when the game
 *    runs, after the held command), so that a client that closes is seen at
 *    once, as the read that finds the end. Peeking a byte (ControlNet_Gone)
 *    would say "not gone" while unread bytes wait, and a client that sent
 *    `step 1`, then `quit`, then closed would hold the channel for the whole
 *    pause, with every new client told "busy". Only a full buffer falls back
 *    to the peek.
 *  - A frame step (rate 0 plus the Step key) ends the pause's wait for one
 *    VBlank, whoever is attached: that VBlank and its Control_Point run as
 *    they do without this. Nothing here runs the clock, a VBlank handler or
 *    guest code, so the stepped game is the one it was without a client.
 *    The pause is the player's until that Control_Point: after a frame step
 *    the game has run one frame, and what waited is served there, in order.
 *    A client's own `step N` taken there still needs N VBlanks, and the pause
 *    brings none (rate 0 on the real clock): the player's pause wins, and the
 *    step waits until they end it (or is answered with an err on a quit).
 * Reentrancy: the reply's idle callback pumps the window, never a wait. */
static int answerable_paused(const char *text)
{
    ControlCommand command;
    char probe[CONTROL_LINE_MAX + 1], error[160];
    int bad;
    snprintf(probe, sizeof(probe), "%s", text); /* the parser cuts its argument up */
    bad = ControlProtocol_Parse(probe, &command, data, error, sizeof(error));
    if (running || owed) return !bad && command.kind == CONTROL_QUIT;
    if (bad) return 1;
    switch (command.kind) {
    case CONTROL_INFO:
    case CONTROL_PEEK:
    case CONTROL_QUIT:
        return 1;
    case CONTROL_STEP:
        return !command.count;
    default:
        return 0;
    }
}

/* A command waits (line_held): read what the client sends on, unparsed, into
 * the line buffer, so that its close is seen (see serve_paused). */
static void watch_held(void)
{
    for (;;) {
        size_t room;
        char *at = ControlLines_Room(&lines, &room);
        long count;
        if (!room) { /* nothing more can be kept: the peek is what is left */
            if (ControlNet_Gone()) detach("the client left while the game is paused");
            return;
        }
        count = ControlNet_Receive(at, room, 0);
        if (count < 0) {
            detach("the client left while the game is paused");
            return;
        }
        if (!count) return;
        ControlLines_Added(&lines, (size_t)count);
    }
}

static void serve_paused(void)
{
    static int serving;
    if (channel != ON || serving) return;
    serving = 1;
    if (!attached) {
        if (!ControlNet_Accept(0)) {
            serving = 0;
            return;
        }
        attach();
    }
    while (!line_held) {
        size_t room;
        char *at;
        long count;
        int got;
        if (send_failed) {
            detach("the client stopped reading while the game is paused");
            break;
        }
        got = ControlLines_Next(&lines, line);
        if (got < 0) {
            /* A reply per command, in order: with a step or a load in flight
             * its reply comes first, as Control_Point (which reads nothing
             * while a step runs) would have it, so the error is owed until
             * the game runs (next_line) or the quit that cuts that step short
             * (handle). Reading goes on: a quit behind it still ends the pause. */
            if (running || owed) long_owed++;
            else send_error("line too long");
            continue;
        }
        if (got > 0) {
            if (!answerable_paused(line)) {
                line_held = 1;
            } else if (handle(line)) {
                break; /* quit */
            }
            continue;
        }
        at = ControlLines_Room(&lines, &room);
        count = ControlNet_Receive(at, room, 0);
        if (count < 0) {
            detach("the client left while the game is paused");
            break;
        }
        if (!count) break;
        ControlLines_Added(&lines, (size_t)count);
    }
    if (attached && line_held) watch_held();
    /* After the reads, so that a client that has closed is seen first and a
     * new one that came at once is taken on the next pass, not turned away. */
    ControlNet_RefuseOthers("err busy: another client is attached\n");
    serving = 0;
}
