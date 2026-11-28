/* The input recorder and player (recorder.h). */
#include "pc/compat/fs.h"
#include "recorder.h"
#include "replay_file.h"
#include "control.h"
#include "control_protocol.h"
#include "notice_queue.h"
#include "pc/debug/monitor.h"
#include "pc/guest/state.h"
#include "pc/mods/import.h"
#include "pc/mods/mods.h"
#include "pc/platform/paths.h"
#include "pc/platform/platform.h"
#include "pc/platform/settings.h"
#include "pc/sdk/display.h"
#include "pc/text/language.h"
#include "pc/tower/tower.h"
#include "pc/compat/signal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

typedef struct {
    uint32_t index;
    uint16_t bits[2], fixed[2];
    uint8_t pad2;
} PadEvent;

#define PENDING_MAX 1024 /* changes between two safe points; a frame has a few VBlanks */

static enum { WAITING, RUNNING } phase;
static int recording, playing, started;
static unsigned start_vblank;        /* the VBlank count the indices count from */
static unsigned start_frame;         /* and the presented frame the frames count from (a state does not carry it) */
static int at_exit;
/* The player's format (replay_file.h): a recording started at run time, or
 * a .yfmreplay playing. Pads only: a host action or a client's command
 * ends it (Recorder_HostAction). */
static int player_record, player_play;
static char zip_path[600];           /* recording: the .yfmreplay it becomes ("" for a plain one) */
static volatile int start_asked;     /* Game > Record replay: at the next point */
static NoticeQueue notices; /* the game's thread only */
static FILE *out;
static char out_path[600];
static unsigned states_every, last_state;
/* Recording: changes noted at the VBlank, written at the next safe point. */
static PadEvent pending[PENDING_MAX], last_written;
static volatile unsigned pending_count, dropped;
static int have_last;
/* Playing: the file's changes, in order. */
static PadEvent *script;
static size_t script_count, script_at;
static unsigned play_end;
static int play_has_end;
static unsigned play_end_frame;
static int clock_written;
/* The safe point Recorder_Point last passed, where a client's commands are taken. */
static unsigned point_index, point_frame;
/* Playing: the C lines, in order. */
typedef struct {
    unsigned index, frame;
    char *line;
} Command;
static Command *commands;
static size_t command_count, command_at;
/* Recorder_Prepare's results, for Recorder_Init: the markers it took and a plain recording MEMORIES_PLAY names. */
static int prepared;
static int boot_taken = REPLAY_MARKER_NONE, next_taken = REPLAY_MARKER_NONE;
static char boot_file[1024], next_file[1024];
static char *plain_play;
static char replay_progress[1200];  /* a player's replay's scratch progress: made the game's by Recorder_Init */
static volatile uint16_t played_fixed[2]; /* ...and the part of them the Japanese buttons leave alone */
static volatile uint16_t played[2]; /* the bits given at the last VBlank, played or recorded */

/* Nothing held: what Recorder_Pads and the deck slot screen read before a recording's first VBlank. */
static void clear_played(void)
{
    played[0] = played[1] = played_fixed[0] = played_fixed[1] = 0;
}

static void begin(void)
{
    started = 1;
    phase = RUNNING;
    start_vblank = Platform_VBlankCount();
    start_frame = Memories_PresentedFrames();
}

static size_t command_room;

static void add_command(unsigned index, unsigned frame, const char *text)
{
    size_t length = strcspn(text, "\r\n");
    char *copy = malloc(length + 1);
    if (!copy) return;
    if (command_count == command_room) {
        Command *grown;
        size_t room = command_room ? command_room * 2 : 64;
        grown = realloc(commands, room * sizeof(*commands));
        if (!grown) {
            free(copy);
            return;
        }
        commands = grown;
        command_room = room;
    }
    memcpy(copy, text, length);
    copy[length] = '\0';
    commands[command_count].index = index;
    commands[command_count].frame = frame;
    commands[command_count++].line = copy;
}

/* What read_script took, given back: a file refused is no script. */
static void drop_script(void)
{
    size_t i;
    for (i = 0; i < command_count; i++) free(commands[i].line);
    free(commands);
    free(script);
    commands = NULL;
    script = NULL;
    script_count = command_count = command_room = 0;
    command_at = script_at = 0;
    play_has_end = 0;
}

static void read_script(const char *path)
{
    FILE *file = fopen(path, "r");
    /* A C line holds a poke of up to CONTROL_DATA_MAX bytes in hex. */
    static char line[CONTROL_LINE_MAX + 64];
    size_t room = 0;
    if (!file) {
        fprintf(stderr, "memories-pc: replay: cannot read %s; the pads stay idle\n", path);
        return;
    }
    while (fgets(line, sizeof(line), file)) {
        unsigned index, b1, f1, b2, f2, c2, frame;
        char seed[9];
        int at = 0;
        if (sscanf(line, "seed %8[0-9a-fA-F]", seed) == 1) {
            setenv("MEMORIES_BOOT_SEED", seed, 1);
        } else if (sscanf(line, "C %u %u %n", &index, &frame, &at) == 2 && at) {
            add_command(index, frame, line + at);
        } else if (sscanf(line, "I %u %x %x %x %x %u", &index, &b1, &f1, &b2, &f2, &c2) == 6) {
            if (script_count == room) {
                PadEvent *grown;
                room = room ? room * 2 : 1024;
                grown = realloc(script, room * sizeof(*script));
                if (!grown) break;
                script = grown;
            }
            script[script_count].index = index;
            script[script_count].bits[0] = (uint16_t)b1;
            script[script_count].fixed[0] = (uint16_t)f1;
            script[script_count].bits[1] = (uint16_t)b2;
            script[script_count].fixed[1] = (uint16_t)f2;
            script[script_count].pad2 = (uint8_t)(c2 != 0);
            script_count++;
        } else if (sscanf(line, "E %u %u", &index, &frame) == 2) {
            play_end = index;
            play_end_frame = frame;
            play_has_end = 1;
        }
    }
    fclose(file);
    fprintf(stderr, "memories-pc: replay: %lu pad changes and %lu client commands from %s%s\n",
            (unsigned long)script_count, (unsigned long)command_count, path, play_has_end ? "" : " (no end: it runs on)");
}

/* How long the mod lines took to make, for the line that says a recording began (record_from_boot,
 * Recorder_Start). They come from what the mods hold in memory (manager.c, Mods_ReplayHash): no file is read. */
static double mod_facts_ms;

/* Which mods the recording was made with, and how they were set (replays.md, "Mods"): `F mod-set:` the active
 * mods in the order they were put in place, each as <id>=<hash>/<kind>/<version> (kind code, data or look: a
 * look-only mod is listed, not compared on a play from boot); `F data-signatures:` what the mods changed in
 * common (cards, packs, the disc); `F mod-settings:` their load order and options as they are applied;
 * `F mod-signature:` what a start state checks. `F mods:` above stays as it was, for older readers. */
static void write_mod_facts(void)
{
    struct timespec began, ended;
    char *set, *options;
    size_t set_need, options_need;
    clock_gettime(CLOCK_MONOTONIC, &began);
    set_need = Mods_ReplaySetLine(NULL, 0) + 1;
    options_need = Mods_ReplaySettingsLine(NULL, 0) + 1;
    set = malloc(set_need);
    options = malloc(options_need);
    if (set) {
        Mods_ReplaySetLine(set, set_need);
        fprintf(out, "F mod-set: %s\n", set[0] ? set : "none");
    }
    fprintf(out, "F data-signatures: cards=%08x packs=%08x disc=%08x\n", Mods_CardSignature(), Mods_PackSignature(),
            Mods_DiscSignature());
    if (options) {
        Mods_ReplaySettingsLine(options, options_need);
        if (options[0]) fprintf(out, "F mod-settings: %s\n", options);
    }
    fprintf(out, "F mod-signature: %08x\n", Mods_Signature());
    free(set);
    free(options);
    clock_gettime(CLOCK_MONOTONIC, &ended);
    mod_facts_ms = (double)(ended.tv_sec - began.tv_sec) * 1000.0 + (double)(ended.tv_nsec - began.tv_nsec) / 1e6;
}

/* What the run was made with: the facts every crash report starts with
 * (monitor.h) that decide what a replay sees, as "F key: value" lines. */
static void write_facts(void)
{
    static const char *const keys[] = {"build: ", "os: "};
    static char facts[MONITOR_FACTS_SIZE];
    char *line, *next, *settings, *mods;
    size_t i, need = Settings_Line(NULL, 0) + 1, mods_need = Mods_EnabledLine(NULL, 0) + 1;
    int wrote_settings = 0, wrote_mods = 0;
    /* The settings and the mods come from their own sources, in buffers as long as the lines, and not through
     * the facts' block, so that a recording holds every key and every mod (the block holds only 4096 bytes for
     * everything, and cuts the last fact when it is full). If memory runs out, the block's own copy is written. */
    settings = malloc(need);
    mods = malloc(mods_need);
    if (settings) Settings_Line(settings, need);
    if (mods) Mods_EnabledLine(mods, mods_need);
    Monitor_Facts(facts, sizeof(facts));
    for (line = facts; line && *line; line = next) {
        next = strchr(line, '\n');
        if (next) *next++ = '\0';
        if (!strncmp(line, "settings: ", 10)) {
            if (settings) fprintf(out, "F settings: %s\n", settings);
            else fprintf(out, "F %s\n", line);
            wrote_settings = 1;
            continue;
        }
        if (!strncmp(line, "mods: ", 6)) {
            if (mods) fprintf(out, "F mods: %s\n", mods[0] ? mods : "none");
            else fprintf(out, "F %s\n", line);
            wrote_mods = 1;
            continue;
        }
        for (i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
            if (!strncmp(line, keys[i], strlen(keys[i]))) fprintf(out, "F %s\n", line);
        }
    }
    if (settings && !wrote_settings) fprintf(out, "F settings: %s\n", settings);
    if (mods && !wrote_mods) fprintf(out, "F mods: %s\n", mods[0] ? mods : "none");
    free(settings);
    free(mods);
    write_mod_facts();
}

static void finish(void)
{
    if (!out) return;
    fprintf(out, "E %u %u\n", started ? Platform_VBlankCount() - start_vblank : 0,
            started ? Memories_PresentedFrames() - start_frame : 0);
    fclose(out);
    out = NULL;
}

/* A notice for the player, queued behind the ones not shown yet (notice_queue.h):
 * one that is a failure is never taken by a later one. */
static void notify(const char *title, const char *format, const char *a, const char *b)
{
    char text[700];
    snprintf(text, sizeof(text), format, a ? a : "", b ? b : "");
    fprintf(stderr, "memories-pc: replay: %s: %s\n", title, text);
    if (NoticeQueue_Push(&notices, title, text, strcmp(title, "Replay saved") != 0))
        fprintf(stderr, "memories-pc: replay: too many notices are waiting: the oldest was dropped\n");
}

/* How a pack ended, told to the player: "Replay saved" (unless `quiet`: the
 * caller said something already, as Recorder_HostAction does) or why not.
 * The game's thread only: notify's buffers are not thread-safe, which is why
 * the pack's own thread never calls it (replay_file.h). */
static void report_pack(const char *file, int failed, const char *why, int quiet)
{
    if (failed) notify("Replay not saved", "The recording could not be packed into %s: %s", file, why);
    else if (!quiet) notify("Replay saved", "%s%s", file, NULL);
    else fprintf(stderr, "memories-pc: replay: saved %s\n", file);
}

/* The packs that ended since the last call, each told once. */
static void packs_ended(void)
{
    char file[1100], why[400];
    int quiet, got;
    while ((got = ReplayFile_PackTake(file, sizeof(file), &quiet, why, sizeof(why))) != 0)
        report_pack(file, got < 0, why, quiet);
}

/* How old a ".partial" or ".parts" must be (by its newest file) to be called a leftover at startup: long
 * enough that no game still recording or packing is taken for dead, a recording that its game has
 * paused for ten minutes included, short enough that a crash's leftovers (about 8 MB each) go at a start
 * an hour later. */
#define LEFTOVER_SECONDS 3600

#define PACK_WAIT_MS 30000 /* about 150 ms on a disk that answers; a stuck one does not hold the exit for ever */

/* The wait's bound: MEMORIES_REPLAY_PACK_WAIT_MS (a test's knob: a pack that is held for longer than it
 * is the one that never ends), else PACK_WAIT_MS. */
static unsigned pack_wait_ms(void)
{
    const char *text = getenv("MEMORIES_REPLAY_PACK_WAIT_MS");
    unsigned long ms = text && *text ? strtoul(text, NULL, 10) : 0;
    return ms ? (unsigned)ms : PACK_WAIT_MS;
}

/* MEMORIES_REPLAY_PACK_HOLD_MS (tests): every pack's thread sleeps this long before it starts reading, so that
 * "a recording to the name of a pack that runs", "a quit while one runs" and "a wait that runs out" do not
 * depend on how fast the zip is made. The time a pack takes is counted from after it. */
static unsigned pack_hold_ms;

static void hold_pack(const char *file)
{
    struct timespec span;
    (void)file;
    span.tv_sec = pack_hold_ms / 1000;
    span.tv_nsec = (long)(pack_hold_ms % 1000) * 1000000L;
    nanosleep(&span, NULL);
}

int Recorder_FinishPacking(void)
{
    unsigned wait = pack_wait_ms();
    int done = ReplayFile_PackWait(NULL, wait);
    if (!done) fprintf(stderr, "memories-pc: replay: a replay is still being packed after %u ms; going on without it\n", wait);
    packs_ended();
    return done;
}

/* The E line and, for a player's recording, the start of its .yfmreplay's
 * packing: the game's thread closes the recording, notes how long it is and
 * hands the folder to a thread of its own (replay_file.h), which writes the
 * zip while the game goes on; packs_ended tells how it went. Only when no
 * thread can be had, or `here` (the game is already ending, inside exit():
 * a thread started there gains nothing), is it packed here, as it always was.
 * 0, or -1 with a notice when that failed. */
static int end_recording(int quiet, int here)
{
    char why[400];
    int failed = 0;
    finish();
    recording = 0;
    started = 0;
    clear_played();
    if (zip_path[0]) {
        struct stat info;
        unsigned long long size = !stat(out_path, &info) ? (unsigned long long)info.st_size : 0;
        if (here || ReplayFile_PackStart(zip_path, size, quiet, why, sizeof(why))) {
            if (!here) fprintf(stderr, "memories-pc: replay: %s Packing %s on the game's thread.\n", why, zip_path);
            failed = ReplayFile_Finish(zip_path, why, sizeof(why)) != 0;
            report_pack(zip_path, failed, why, quiet);
        }
        zip_path[0] = '\0';
    }
    return failed;
}

static int stop_recording(int quiet);

/* Closing the game: a recording is ended, and the packs under way are waited
 * for (bounded), so that the file is whole when the process is gone. */
static void at_exit_end(void)
{
    if (recording) end_recording(1, 1);
    Recorder_FinishPacking();
}

/* The header: what made it, and where it starts. */
static void write_header(const char *state)
{
    fprintf(out, "yfm-recording 1\nbuild %08x\n", (unsigned)Memories_StateBuildId());
    if (state && *state) fprintf(out, "start state %s\n", state);
    else {
        const char *seed = getenv("MEMORIES_BOOT_SEED");
        fprintf(out, "start boot\n");
        if (seed && *seed) fprintf(out, "seed %s\n", seed);
    }
    write_facts();
    fflush(out);
    if (!at_exit) {
        at_exit = 1;
        atexit(at_exit_end);
    }
}

/* A recording's next line, whole, whatever its length (a settings line grows with the settings), in *line, a
 * heap buffer of *capacity bytes. 1 for a line, 0 at the end of the file or for one a header cannot have (a
 * megabyte long), -1 when memory ran out. */
static int header_line(FILE *file, char **line, size_t *capacity)
{
    size_t length = 0;
    for (;;) {
        if (*capacity - length < 4096) {
            char *grown;
            if (*capacity >= (1u << 20)) return 0;
            grown = realloc(*line, *capacity * 2);
            if (!grown) return -1;
            *line = grown;
            *capacity *= 2;
        }
        if (!fgets(*line + length, (int)(*capacity - length), file)) {
            if (!length) return 0;
            break;
        }
        length += strlen(*line + length);
        /* A NUL in the line ends strlen early (the next read then starts over where it stopped, which is
         * progress: fgets always takes at least a character), and a length of 0 is no place to look behind. */
        if (length && (*line)[length - 1] == '\n') break;
    }
    (*line)[strcspn(*line, "\r\n")] = '\0';
    return 1;
}

/* What a recording's header says that a play must know before the game starts: its format, its clock and its
 * game settings. The header is the file's first lines: the F facts, and the clock's, written with the first
 * point, ahead of the first pad change. */
typedef struct {
    int format;
    int real_clock;
    int from_here;     /* "start state": a play from a start state, not from boot */
    unsigned build;    /* the build that made it (0 when the file says none) */
    char *settings;    /* "key=value ..." or NULL */
    char *mods;        /* F mods: the ids the player had on (a file without F mod-set), or NULL */
    char *mod_set;     /* F mod-set: "<id>=<hash>/<kind>/<version> ...", or NULL */
    char *mod_settings; /* F mod-settings: "mod.<id>.<key>=<value> ...", or NULL */
} ReplayHeader;

static void free_header(ReplayHeader *header)
{
    free(header->settings);
    free(header->mods);
    free(header->mod_set);
    free(header->mod_settings);
    memset(header, 0, sizeof(*header));
}

/* A header line's text after `key`, kept; -1 when memory ran out. */
static int keep_text(char **where, const char *text)
{
    free(*where);
    return (*where = strdup(text)) ? 0 : -1;
}

static int read_header(const char *path, ReplayHeader *header)
{
    FILE *file = fopen(path, "r");
    size_t capacity = 8192;
    char *line = malloc(capacity);
    int more = line && file ? 1 : -1, lines = 0;
    memset(header, 0, sizeof(*header));
    header->format = 1;
    while (more > 0 && lines++ < 200 && (more = header_line(file, &line, &capacity)) > 0) {
        int format;
        unsigned build;
        if (sscanf(line, "yfm-recording %d", &format) == 1) {
            header->format = format;
        } else if (sscanf(line, "build %x", &build) == 1) {
            header->build = build;
        } else if (!strncmp(line, "start state", 11)) {
            header->from_here = 1;
        } else if (!strncmp(line, "F settings: ", 12)) {
            if (keep_text(&header->settings, line + 12)) more = -1;
        } else if (!strncmp(line, "F mods: ", 8)) {
            if (keep_text(&header->mods, line + 8)) more = -1;
        } else if (!strncmp(line, "F mod-set: ", 11)) {
            if (keep_text(&header->mod_set, line + 11)) more = -1;
        } else if (!strncmp(line, "F mod-settings: ", 16)) {
            if (keep_text(&header->mod_settings, line + 16)) more = -1;
        } else if (!strncmp(line, "F clock: ", 9)) {
            header->real_clock = !strcmp(line + 9, "real");
        } else if (strncmp(line, "build ", 6) && strncmp(line, "start ", 6) && strncmp(line, "F ", 2)) {
            break; /* the pads and the frames: the body */
        }
    }
    if (file) fclose(file);
    free(line);
    return more < 0 ? -1 : 0;
}

/* The replay's own mod-data/ is empty when a play starts: ReplayFile_Open removed the whole of replays/.playing
 * (and #544's sweep of leftovers only takes ".partial" files and ".parts" folders of replays/, never this one),
 * and what is there still, because a file could not be removed, is not used: the mods' data goes under a folder
 * of this start's own. `folder` is the replay's folder; it is left as it is, or made another one. */
static void fresh_mod_data(char *folder, size_t size)
{
    char data[1300];
    struct stat info;
    if (snprintf(data, sizeof(data), "%s/mod-data", folder) >= (int)sizeof(data)) return;
    if (!stat(data, &info)) Mods_ImportRemoveTree(data);
    if (!stat(data, &info)) {
        char other[1300];
        snprintf(other, sizeof(other), "%s/fresh-%lu", folder, (unsigned long)time(NULL));
        fprintf(stderr, "memories-pc: replay: %s could not be emptied: the mods' data goes under %s\n", data, other);
        snprintf(folder, size, "%s", other);
    }
}

/* The build that made the replay playing, for the differences told at the start (0: it says none). */
static unsigned replay_build;
/* The mods (and the data) of the replay, laid over the player's before the mods are read (mods.h,
 * Mods_ReplayBegin), and the replay's own folder for what its mods store (paths.h, Paths_SetModDataDir). A file
 * from before the mod lines names the mods the player had on (`F mods:`) and no more: no hash, no options. A
 * file with neither (older than the replays' mods) leaves the player's mods as they are. */
static void apply_replay_mods(ReplayHeader *header, const char *recording)
{
    char folder[1200], *word, *next;
    int count = 0, options = 0;
    size_t length = strlen(recording);
    if (length < sizeof(folder)) {
        memcpy(folder, recording, length + 1);
        while (length && folder[length - 1] != '/' && folder[length - 1] != '\\') length--;
        if (length) {
            folder[length - 1] = '\0';
            fresh_mod_data(folder, sizeof(folder));
            Paths_SetModDataDir(folder);
        }
    }
    if (!header->mod_set && !header->mods) return;
    Mods_ReplayBegin(header->from_here);
    if (header->mod_set) {
        for (word = header->mod_set; word && *word; word = next) {
            char *equals, *slash, *last, *code, version[64];
            char target[32] = "";
            unsigned hash, fingerprint = 0;
            next = strchr(word, ' ');
            if (next) *next++ = '\0';
            equals = strchr(word, '=');
            if (!equals) continue;
            *equals = '\0';
            if (sscanf(equals + 1, "%8x", &hash) != 1) continue;
            slash = strchr(equals + 1, '/');
            last = slash ? strchr(slash + 1, '/') : NULL;
            /* <hash>/<kind>/<version>[/<target>:<code fingerprint>] */
            if (last && (code = strchr(last + 1, '/')) != NULL) {
                char *colon;
                *code++ = '\0';
                if ((colon = strchr(code, ':')) != NULL && (size_t)(colon - code) < sizeof(target)) {
                    *colon = '\0';
                    snprintf(target, sizeof(target), "%s", code);
                    fingerprint = (unsigned)strtoul(colon + 1, NULL, 16);
                }
            }
            ReplayFile_UnescapeWord(version, sizeof(version), last ? last + 1 : "");
            if (!Mods_ReplayAdd(word, hash, 1, slash && !strncmp(slash + 1, "look/", 5), version, target, fingerprint)) count++;
        }
    } else {
        for (word = header->mods; word && *word; word = next) {
            next = strchr(word, ' ');
            if (next) *next++ = '\0';
            if (strcmp(word, "none") && !Mods_ReplayAdd(word, 0, 0, 0, "", NULL, 0)) count++;
        }
    }
    for (word = header->mod_settings; word && *word; word = next) {
        char *equals;
        next = strchr(word, ' ');
        if (next) *next++ = '\0';
        equals = strchr(word, '=');
        if (!equals) continue;
        *equals = '\0';
        options += Mods_ReplaySetting(word, (int)strtol(equals + 1, NULL, 10));
    }
    fprintf(stderr, "memories-pc: replay: %d mods and %d of their settings follow the recording; the player's own "
                    "mods and settings.txt are left as they are\n", count, options);
}

/* The game's settings of a replay, laid over the player's for this run (settings.h, Settings_Override): every G
 * and P setting of the file's `F settings:` line. A key the line lacks (a file that predates a setting) stays
 * the player's. Its mods go the same way (apply_replay_mods). 0, or -1 with a notice when the file is no one to
 * play: made by a newer format, or on the real-time clock, where each VBlank came at its own moment. */
static int apply_replay_settings(const char *file, const char *recording)
{
    ReplayHeader header;
    char *word, *next;
    int count = 0;
    if (read_header(recording, &header)) {
        free_header(&header);
        notify("Replay not played", "%s could not be read: out of memory.", file, NULL);
        return -1;
    }
    if (header.format > 1) {
        free_header(&header);
        notify("Replay not played", "%s was made by a newer version of the game, which this one cannot play.", file,
               NULL);
        return -1;
    }
    if (header.real_clock) {
        free_header(&header);
        notify("Replay not played",
               "%s was recorded on the real-time clock, where each frame came at its own moment: it cannot be played "
               "back.", file, NULL);
        return -1;
    }
    for (word = header.settings; word && *word; word = next) {
        char *equals;
        int id;
        next = strchr(word, ' ');
        if (next) *next++ = '\0';
        equals = strchr(word, '=');
        if (!equals || !equals[1]) continue;
        *equals = '\0';
        id = Settings_IdForKey(word);
        if (id < 0 || !Settings_InReplay((SettingId)id)) continue;
        Settings_Override((SettingId)id, (int)strtol(equals + 1, NULL, 10));
        count++;
    }
    fprintf(stderr, "memories-pc: replay: %d game settings follow the recording; the player's settings.txt is left "
                    "as it is\n", count);
    replay_build = header.build;
    apply_replay_mods(&header, recording);
    free_header(&header);
    return 0;
}

/* What a notice adds once the replay no longer drives the game and the game goes on in this process: its state is
 * the replay's, so what is saved now goes to the replay's own copy of the saves, memory cards and mod data (the
 * progress folder and mod-data redirects stay, paths.h) and never to the player's own, and is lost when the game
 * restarts; and the mods the replay turned on or off stay that way until then (the Mods window says so). */
static const char *after_stop(void)
{
    static char text[300];
    if (!player_play) return "";
    snprintf(text, sizeof(text), " Anything saved now goes to the replay's own copy and is lost when the game restarts.%s",
             Mods_ReplayHeld() && Mods_ReplayChanged() ? " The mods it turned on or off stay that way until then." : "");
    return text;
}

/* The settings a replay laid over the player's go back to the player's when it stops driving the game and the
 * game goes on in this process (a host action ended it, its end came, or its start state did not load): the pads
 * are the player's again, and so is what the menu shows. A process that ends has nothing to put back. */
static void release_settings(void)
{
    int count;
    if (player_play) Mods_ReplayOver();   /* the replay's mods stay until a restart, and the refusals say so */
    if (player_play)
        fprintf(stderr, "memories-pc: replay: saves go to %s and mod data to %s, never the player's own, until the game restarts\n",
                Paths_ProgressDir() ? Paths_ProgressDir() : "(none)", Paths_ModDataDir() ? Paths_ModDataDir() : "(none)");
    if (player_play && Mods_ReplayHeld() && Mods_ReplayChanged())
        fprintf(stderr, "memories-pc: replay: the replay's mods stay on until the game restarts (%d changed from the player's own)\n",
                Mods_ReplayChanged());
    if (player_play && (count = Settings_DropOverrides()) != 0) {
        Platform_ApplyDisplaySettings();
        fprintf(stderr, "memories-pc: replay: the replay is over: the player's own game settings are back (%d)\n", count);
    }
}

/* A game or picture setting changed while a player's recording runs (the menu, or any other way: this watches
 * Settings_Set, where the menu's replay_breaker only knows its own rows) is not in the file: the recording ends
 * with a notice. A play's settings are the replay's and are not set (Settings_Set under an override tells no
 * observer). */
static void setting_changed(SettingId id, int value)
{
    char what[64];
    (void)value;
    /* A language chosen takes effect at the next launch: nothing in this run changes (menu.c, choose_language). */
    if (!recording || !player_record || !Settings_InReplay(id) || id == SET_LANGUAGE) return;
    snprintf(what, sizeof(what), "A game setting (%s)", Settings_Key(id));
    Recorder_HostAction(what);
}

/* MEMORIES_REPLAY_SET_AT=<VBlank>:<key>=<value> (tests): the setting is set at the first safe point from that
 * VBlank of the recording or the play, as the menu does between two frames. A headless run has no menu. */
static int set_at_id = -1, set_at_value;
static unsigned set_at_index;
/* MEMORIES_REPLAY_SAVE_AT=<VBlank>[,<VBlank>...] (tests): the settings are saved at the first safe point from each
 * VBlank of the process (not of the recording: it works after a play has stopped too), as a moved window or the
 * menu does. A headless run saves nothing by itself, so "the play never wrote the viewer's settings.txt" would
 * else be true of any code. */
static unsigned save_at[4];
static int save_at_count, save_at_next;

static void set_at_parse(void)
{
    const char *text = getenv("MEMORIES_REPLAY_SET_AT");
    char key[64];
    if (text && *text && sscanf(text, "%u:%63[^=]=%d", &set_at_index, key, &set_at_value) == 3)
        set_at_id = Settings_IdForKey(key);
    text = getenv("MEMORIES_REPLAY_SAVE_AT");
    while (text && *text && save_at_count < 4) {
        char *end;
        save_at[save_at_count++] = (unsigned)strtoul(text, &end, 10);
        text = *end == ',' ? end + 1 : NULL;
    }
}

/* A .yfmreplay to play (MEMORIES_PLAY, or the one File > Play replay...
 * left for this start): unpacked, its progress made the game's for this
 * run, its start state the one loaded at startup, its game settings laid
 * over the player's. 0 with the recording's path in `recording`, -1 when it
 * cannot be played (with a notice). */
static int open_player_replay(const char *file, char *recording, size_t size)
{
    static char state[1200];
    char why[400], *progress = replay_progress;
    if (ReplayFile_Open(file, recording, size, state, sizeof(state), progress, sizeof(replay_progress), why, sizeof(why))) {
        notify("Replay not played", "%s could not be read: %s", file, why);
        return -1;
    }
    read_script(recording);
    /* Players' replays hold the pads only: a poke or a jump is the control
     * channel's, which a stranger's file has no business running. */
    if (command_count) {
        notify("Replay not played",
               "%s holds control commands (a poke or a jump), which a player's replay never has; it was not played.",
               file, NULL);
        drop_script();
        return -1;
    }
    if (apply_replay_settings(file, recording)) {
        drop_script();
        return -1;
    }
    if (state[0]) setenv("MEMORIES_LOAD_STATE", state, 1);
    else unsetenv("MEMORIES_LOAD_STATE");
    player_play = 1;
    fprintf(stderr, "memories-pc: replay: playing %s (the saves it writes go to %s)\n", file, progress);
    return 0;
}

/* A .yfmreplay to record from the game's first frame (Game > Record replay
 * from boot..., which restarted the game for it): the same working folder
 * and header as Recorder_Start's, with no start state, and the progress
 * copied before the game reads any of it. 0, or -1 with a notice. */
static int record_from_boot(const char *file)
{
    char recording_path[sizeof(out_path)], state[sizeof(out_path) + 16], why[300];
    if (strlen(file) >= sizeof(zip_path)) {
        notify("Recording not started", "The path is too long: %s", file, NULL);
        return -1;
    }
    /* `state` names where a start state would go; none is ever written. */
    if (ReplayFile_Begin(file, recording_path, sizeof(recording_path), state, sizeof(state), why, sizeof(why))) {
        ReplayFile_Abandon(file);
        notify("Recording not started", "%s", why, NULL);
        return -1;
    }
    snprintf(out_path, sizeof(out_path), "%s", recording_path);
    if (!(out = fopen(recording_path, "w"))) {
        ReplayFile_Abandon(file);
        notify("Recording not started", "Could not write %s.", recording_path, NULL);
        return -1;
    }
    write_header(NULL);
    snprintf(zip_path, sizeof(zip_path), "%s", file);
    recording = 1;
    player_record = 1;
    fprintf(stderr, "memories-pc: record: recording to %s from boot (the mods hashed in %.3f ms)\n", file, mod_facts_ms);
    return 0;
}

static int replay_installed(const char *id)
{
    int i;
    for (i = 0; i < Mods_Count(); i++)
        if (!strcmp(Mods_Id(i), id)) return !Mods_Removed(i) && !Mods_Failed(i);   /* gone or not loading: not here */
    return 0;
}

int Recorder_PlayWarning(const char *file, char *text, size_t size)
{
    return ReplayFile_Warning(file, replay_installed, Language_Available, Language_Label, text, size);
}

void Recorder_Prepare(void)
{
    static char unpacked[1200];
    const char *play = getenv("MEMORIES_PLAY");
    if (prepared) return;
    prepared = 1;
    /* Both taken at every start, MEMORIES_PLAY or not, so a request that is
     * not honoured does not come back. One that was there and was refused
     * (too old: the restart took long, or never came; or it could not be
     * removed) is told to the player, who asked for something. Taken here,
     * in the game's own process (main.c calls this after the Windows
     * monitor's process has returned: the monitor never takes one). */
    boot_taken = ReplayFile_TakeNextRecord(boot_file, sizeof(boot_file));
    next_taken = ReplayFile_TakeNext(next_file, sizeof(next_file));
    if (next_taken == 0) {
        if (play && *play) fprintf(stderr, "memories-pc: replay: MEMORIES_PLAY is set: replays/next.txt is not played\n");
        else play = next_file;
    } else if (next_taken == REPLAY_MARKER_DROPPED) {
        notify("Replay not played",
               "The request to play a replay (replays/next.txt) was too old to be honoured, or could not be removed. "
               "File > Play replay... asks again.", NULL, NULL);
    }
    if (boot_taken == REPLAY_MARKER_DROPPED) {
        notify("Recording not started",
               "The request to record from boot (replays/next-record.txt) was too old to be honoured, or could not "
               "be removed: the game took too long to restart, or did not restart. Game > Record replay from boot... "
               "asks again.", NULL, NULL);
    }
    if (play && *play && ReplayFile_Is(play)) {
        /* Read now, before the settings are loaded and the mods and the text are built: the replay's game
         * settings go over the player's (settings.h, Settings_Override), the language included. */
        if (!open_player_replay(play, unpacked, sizeof(unpacked))) playing = 1;
    } else if (play && *play) {
        plain_play = strdup(play);
    }
}

/* The first way this game differs from the replay playing (the mods, the build), kept for the notice a start state
 * that does not load gets. */
static char differs_first[300];

/* Once the mods are loaded: how this game differs from what the replay was made with, one stderr line each
 * ("replay: differs: ..."), and nothing else is said or refused (notes/replays.md, "Mods"): most differences
 * never show on screen. MEMORIES_REPLAY_STRICT=1 is a gate for scripts: any difference refuses, exit status 3. */
static void report_differences(void)
{
    char lines[2048], *line, *next;
    int count = Mods_ReplayDifferences(lines, sizeof(lines)), shown = 0;
    const char *strict = getenv("MEMORIES_REPLAY_STRICT");
    for (line = count ? lines : NULL; line && *line; line = next) {
        next = strchr(line, '\n');
        if (next) *next++ = '\0';
        fprintf(stderr, "memories-pc: replay: differs: %s\n", line);
        if (!differs_first[0]) snprintf(differs_first, sizeof(differs_first), "%s.", line);
        shown++;
    }
    if (count > shown) fprintf(stderr, "memories-pc: replay: differs: %d more mods\n", count - shown);
    if (replay_build && replay_build != (unsigned)Memories_StateBuildId()) {
        fprintf(stderr, "memories-pc: replay: differs: build: recorded %08x, here %08x\n", replay_build,
                (unsigned)Memories_StateBuildId());
        count++;
    }
    if (count && strict && *strict && strcmp(strict, "0")) {
        fprintf(stderr, "memories-pc: replay: refused: it differs from this game in %d ways (MEMORIES_REPLAY_STRICT)\n",
                count);
        fflush(stderr);
        exit(3);
    }
}

void Recorder_Init(void)
{
    const char *record = getenv("MEMORIES_RECORD");
    const char *state, *every = getenv("MEMORIES_RECORD_STATES");
    const char *hold = getenv("MEMORIES_REPLAY_PACK_HOLD_MS");
    int boot_asked;
    Recorder_Prepare(); /* for a start that did not (main.c does it, before the window) */
    boot_asked = !boot_taken;
    Settings_Observe(setting_changed);
    set_at_parse();
    if (hold && *hold && (pack_hold_ms = (unsigned)strtoul(hold, NULL, 10)) != 0) ReplayFile_SetPackHook(hold_pack);
    /* What an earlier game left in replays/ (a pack cut off by a kill or a crash): not the file this start
     * records to from its first frame, which has its own folder made below, and not what is fresh (a
     * game that shares the folder). The marker was taken by Recorder_Prepare: its name is still here. */
    ReplayFile_RemoveLeftovers(boot_asked ? boot_file : NULL, LEFTOVER_SECONDS);
    /* Not in Recorder_Prepare: the start still migrates the player's older saves (Paths_MigrateLegacySaves, in
     * Platform_Open), which are the player's, not the replay's. */
    if (player_play) Paths_SetProgressDir(replay_progress);
    if (plain_play) {
        playing = 1;
        read_script(plain_play);
    }
    state = getenv("MEMORIES_LOAD_STATE");
    /* The text is built by now (main.c): a replay in a language this game has no text for plays in English (US)
     * (language.c says so in the log only), and parts from its recording where the text shows. Told once, and
     * played on. A replay from a start state is refused by the state's own language check instead. */
    if (player_play && !(state && *state) && Settings_Get(SET_LANGUAGE) != Language_Current()) {
        notify("Replay language not installed",
               "This replay was recorded in %s, which is not installed here: it may not play as it was recorded.",
               Language_Label(Settings_Get(SET_LANGUAGE)), NULL);
    }
    if (player_play) report_differences();
    if (record && *record) {
        snprintf(out_path, sizeof(out_path), "%s", record);
        out = fopen(record, "w");
        if (!out) {
            fprintf(stderr, "memories-pc: record: cannot write %s\n", record);
        } else {
            recording = 1;
            write_header(state);
        }
    }
    if (boot_asked) {
        if ((record && *record) || playing || (state && *state)) {
            notify("Recording not started",
                   "The marker replays/next-record.txt asked for a recording from boot, but this start was already "
                   "to record or play something else (MEMORIES_RECORD, MEMORIES_PLAY, MEMORIES_LOAD_STATE or "
                   "the marker replays/next.txt).", NULL, NULL);
        } else {
            record_from_boot(boot_file);
        }
    }
    states_every = every ? (unsigned)strtoul(every, NULL, 10) : 0;
    if (!recording && !playing) return;
    /* Only the virtual clock replays, with the sound mixed as it steps. */
    Platform_SetVirtualClock(1);
    Platform_SetSteppedAudio(1);
    /* From boot the indices are the VBlank count; from a state they start
     * once the state is in (Recorder_Point). */
    if (state && *state) phase = WAITING;
    else begin();
}

void Recorder_Pads(uint16_t bits[2], uint16_t fixed[2], int *pad2_connected)
{
    unsigned index;
    if (!recording && !playing) return;
    if (phase != RUNNING) {
        /* Until the start state is in: the same nothing, recording or playing. */
        bits[0] = bits[1] = fixed[0] = fixed[1] = 0, *pad2_connected = 0;
        clear_played();
        return;
    }
    index = Platform_VBlankCount() - start_vblank;
    if (playing) {
        while (script_at < script_count && script[script_at].index <= index) script_at++;
        if (script_at) {
            const PadEvent *event = &script[script_at - 1];
            bits[0] = event->bits[0];
            bits[1] = event->bits[1];
            fixed[0] = event->fixed[0];
            fixed[1] = event->fixed[1];
            *pad2_connected = event->pad2;
        } else {
            bits[0] = bits[1] = fixed[0] = fixed[1] = 0;
            *pad2_connected = 0;
        }
    }
    /* A mod's host->pad reads these, recording or playing, so both see the
     * same bits (Recorder_HostPad). */
    played[0] = bits[0];
    played[1] = bits[1];
    played_fixed[0] = fixed[0];
    played_fixed[1] = fixed[1];
    if (recording) {
        PadEvent event;
        event.index = index;
        event.bits[0] = bits[0];
        event.bits[1] = bits[1];
        event.fixed[0] = fixed[0];
        event.fixed[1] = fixed[1];
        event.pad2 = (uint8_t)(*pad2_connected != 0);
        if (pending_count < PENDING_MAX) pending[pending_count++] = event;
        else dropped++;
    }
}

void Recorder_Command(const char *line)
{
    if (player_record || player_play) {
        Recorder_HostAction("A control client's command");
        return;
    }
    if (!recording || !out || phase != RUNNING) return;
    fprintf(out, "C %u %u %s\n", point_index, point_frame, line);
    fflush(out);
}
uint16_t Recorder_HostPad(int port, uint16_t live)
{
    return playing || (recording && phase == RUNNING) ? played[port & 1] : live;
}

int Recorder_DeckScreenPad(uint16_t *bits, uint16_t *fixed)
{
    if (!playing && !recording) return 0;
    /* Until the start state is in the game gets nothing (Recorder_Pads), so the screen gets nothing: and it
     * still does not read the keys. */
    if (phase != RUNNING) {
        *bits = *fixed = 0;
        return 1;
    }
    *bits = played[0];
    *fixed = played_fixed[0];
    return 1;
}

void Recorder_Point(unsigned frame)
{
    unsigned index, i;
    packs_ended();
    if (save_at_next < save_at_count && Platform_VBlankCount() >= save_at[save_at_next]) {
        save_at_next++;
        Settings_Save();
        fprintf(stderr, "memories-pc: replay: the settings were saved at VBlank %u (MEMORIES_REPLAY_SAVE_AT)\n", Platform_VBlankCount());
    }
    if (start_asked) {
        /* Game > Record replay, taken at this state point. Does not return
         * when it starts (the start state is loaded). */
        char file[600], why[300];
        start_asked = 0;
        if (ReplayFile_NewName(file, sizeof(file))) {
            notify("Recording not started", "No name could be made for the replay in %s.", Paths_UserDir(), NULL);
        } else if (Recorder_Start(file, why, sizeof(why))) {
            notify("Recording not started", "%s", why, NULL);
        }
    }
    if (!recording && !playing) return;
    if (phase == WAITING) {
        if (!Memories_StateStartupDone()) return;
        if (player_play && Memories_StateStartupFailed()) {
            /* Played on a game booting from scratch, the pads would mean nothing. */
            char more[700];
            playing = 0;
            release_settings();
            snprintf(more, sizeof(more), "%s%s%s", differs_first[0] ? " This game differs from the recording: " : "", differs_first,
                     after_stop());
            notify("Replay not played",
                   "Its start state could not be loaded (made by another version of the game, or damaged): "
                   "the reason is in the log.%s", more, NULL);
            return;
        }
        begin();
    }
    index = Platform_VBlankCount() - start_vblank;
    frame -= start_frame;
    if (set_at_id >= 0 && index >= set_at_index) {
        int id = set_at_id;
        set_at_id = -1;
        Settings_Set((SettingId)id, set_at_value);
    }
    if (recording && out) {
        /* The VBlank's buffer, taken whole: with MEMORIES_CLOCK=interrupt
         * the timer may append to it at any moment. */
        static PadEvent taken[PENDING_MAX];
        unsigned count;
        sigset_t set, previous;
        sigemptyset(&set);
        sigaddset(&set, SIGALRM);
        sigprocmask(SIG_BLOCK, &set, &previous);
        count = pending_count;
        memcpy(taken, pending, count * sizeof(*taken));
        pending_count = 0;
        sigprocmask(SIG_SETMASK, &previous, NULL);
        if (!clock_written) {
            /* Only the virtual clock replays: a run on the real-time clock
             * met each VBlank at its own moment (notes/agent-control.md). */
            clock_written = 1;
            fprintf(out, "F clock: %s\n", Platform_VirtualClock() ? "virtual" : "real");
            if (!Platform_VirtualClock()) {
                fprintf(stderr, "memories-pc: record: the real-time clock runs: this recording will not play back "
                                "(MEMORIES_DETERMINISTIC=1 makes one that does)\n");
            }
        }
        for (i = 0; i < count; i++) {
            const PadEvent *event = &taken[i];
            if (have_last && !memcmp(event->bits, last_written.bits, sizeof(event->bits)) &&
                !memcmp(event->fixed, last_written.fixed, sizeof(event->fixed)) && event->pad2 == last_written.pad2) {
                continue;
            }
            fprintf(out, "I %u %04x %04x %04x %04x %u\n", event->index, event->bits[0], event->fixed[0],
                    event->bits[1], event->fixed[1], event->pad2);
            last_written = *event;
            have_last = 1;
        }
        if (dropped) {
            fprintf(stderr, "memories-pc: record: %u VBlanks of input were dropped (too many between two frames)\n",
                    dropped);
            dropped = 0;
        }
        fprintf(out, "H %u %u %016llx\n", index, frame, Memories_VramHash());
        /* A .yfmreplay carries no checkpoint (its parts folder goes when it is packed). */
        if (states_every && !zip_path[0] && index - last_state >= states_every) {
            char path[700];
            snprintf(path, sizeof(path), "%s.%u.state", out_path, index);
            if (!Memories_StateSaveHere(path)) {
                fprintf(out, "S %u %u %s\n", index, frame, path);
                last_state = index;
            }
        }
        fflush(out);
    }
    point_index = index;
    point_frame = frame;
    /* The client's commands taken at this point, or at one passed (a play
     * that took another path, which the check reports by its frames). */
    while (playing && command_at < command_count &&
           (commands[command_at].index < index ||
            (commands[command_at].index == index && commands[command_at].frame <= frame))) {
        Command *command = &commands[command_at++];
        if (command->index != index || command->frame != frame) {
            fprintf(stderr, "memories-pc: replay: the command of VBlank %u frame %u comes at VBlank %u frame %u\n",
                    command->index, command->frame, index, frame);
        }
        if (recording && out) {
            fprintf(out, "C %u %u %s\n", command->index, command->frame, command->line);
            fflush(out);
        }
        if (Control_Apply(command->line)) {
            fprintf(stderr, "memories-pc: replay: the game refused the command of VBlank %u: %.80s\n",
                    command->index, command->line);
        }
    }
    /* The end: its VBlank and its frame (a game closed between two VBlanks
     * presents twice in the last one). A player's replay in a window pauses
     * there, and offers the way back; any other play ends the game, as does
     * one with a control client (MEMORIES_CONTROL): a script that plays a
     * replay waits for the game to end, and a pause (which answers a client's
     * info and quit, control.c) is no end. A restart drops MEMORIES_CONTROL (Platform_RestartGame),
     * so File > Play replay... keeps its pause, unless a scripted check
     * puts the variable back through MEMORIES_RESTART_ENV: then it expects
     * a client and the play ends the game. The rule keys on the variable and
     * not on an attached client: the variable is there from the game's
     * start, and the game waits for the client at start
     * (MEMORIES_CONTROL_WAIT), so a client that is late, or has left, does
     * not turn the end into a pause that a script then waits on forever. */
    if (playing && play_has_end && (index > play_end || (index == play_end && frame >= play_end_frame))) {
        const char *control = getenv("MEMORIES_CONTROL");
        fprintf(stderr, "memories-pc: replay: the recording ends at VBlank %u; done\n", play_end);
        playing = 0;
        release_settings();
        if (player_play && !getenv("MEMORIES_HEADLESS") && !(control && *control)) {
            Platform_SetClockRate(0);
            notify("Replay finished", "The replay is over. File > Stop replay goes back to the title.%s", after_stop(), NULL);
        } else {
            Platform_RequestQuit();
        }
    }
}

/* Recording from here: the virtual clock and the stepped mixer from this
 * VSync on, a start state taken here and loaded at once, so that the
 * recording begins as a play of it does: at the first VSync after a load,
 * with only what the state holds. `path` is a .yfmreplay, packed when the
 * recording stops (replay_file.h), or a plain recording, its start state
 * beside it as `path`.start.state. */
int Recorder_Start(const char *path, char *why, size_t why_size)
{
    char recording_path[sizeof(out_path)], state[sizeof(out_path) + 16];
    int packed = ReplayFile_Is(path);
    if (recording || playing || player_play) {
        snprintf(why, why_size, recording ? "Already recording." :
                 playing ? "A replay is playing." : "A replay was played: File > Stop replay goes back to the title first.");
        return -1;
    }
    if (strlen(path) >= sizeof(zip_path)) {
        snprintf(why, why_size, "The path is too long.");
        return -1;
    }
    /* The start state is a save: a tower whose mod turns save states off
     * refuses it (state.c's save does too, but says only "not saved"). Asked
     * first, so nothing is set up and the player is told why. */
    if (Tower_Guard(TOWER_GUARD_SAVE_STATE, 0, why, why_size)) return -1;
    if (packed) {
        if (ReplayFile_Begin(path, recording_path, sizeof(recording_path), state, sizeof(state), why, why_size)) {
            ReplayFile_Abandon(path); /* a copy that failed halfway left its folder */
            return -1;
        }
    } else {
        snprintf(recording_path, sizeof(recording_path), "%s", path);
        snprintf(state, sizeof(state), "%s.start.state", path);
    }
    snprintf(out_path, sizeof(out_path), "%s", recording_path);
    if (!(out = fopen(recording_path, "w"))) {
        snprintf(why, why_size, "Could not write %.200s.", recording_path);
        if (packed) ReplayFile_Abandon(path);
        return -1;
    }
    Platform_SetSteppedAudio(1);
    Platform_SetVirtualClock(1);
    if (Memories_StateSaveHere(state)) {
        snprintf(why, why_size, "The start state was not saved (not at a state point: try again).");
        fclose(out);
        out = NULL;
        remove(recording_path);
        Platform_SetVirtualClock(0);
        Platform_SetSteppedAudio(0);
        if (packed) ReplayFile_Abandon(path);
        return -1;
    }
    write_header(packed ? "start.state" : state);
    snprintf(zip_path, sizeof(zip_path), "%s", packed ? path : "");
    clear_played();
    recording = 1;
    player_record = 1;
    started = 0;
    phase = WAITING;
    have_last = 0;
    pending_count = dropped = 0;
    clock_written = 0;
    last_state = 0;
    fprintf(stderr, "memories-pc: record: recording to %s from a state taken at VBlank %u (the mods hashed in %.3f ms)\n",
            path, Platform_VBlankCount(), mod_facts_ms);
    /* Returns only when the load was refused. */
    Memories_StateLoadHere(state, why, why_size);
    zip_path[0] = '\0';
    stop_recording(1);
    remove(recording_path);
    if (packed) ReplayFile_Abandon(path);
    return -1;
}

/* Ends a recording: 0 when it is on its way to a file (or needs none), -1
 * when it was not saved (with a notice). The time it takes the game's thread
 * is in the log: the pack itself is not part of it. */
static int stop_recording(int quiet)
{
    struct timespec began, ended;
    int failed;
    clock_gettime(CLOCK_MONOTONIC, &began);
    failed = end_recording(quiet, 0);
    clock_gettime(CLOCK_MONOTONIC, &ended);
    fprintf(stderr, "memories-pc: record: stopped, %.2f ms on the game's thread\n",
            (double)(ended.tv_sec - began.tv_sec) * 1000.0 + (double)(ended.tv_nsec - began.tv_nsec) / 1e6);
    player_record = 0;
    if (!playing) {
        Platform_SetVirtualClock(0);
        Platform_SetSteppedAudio(0);
    }
    return failed;
}

int Recorder_Stop(void)
{
    if (!recording) return -1;
    stop_recording(0); /* "Replay saved" comes when the pack is done (packs_ended) */
    return 0;
}

int Recorder_Recording(void) { return recording; }
int Recorder_PlayingReplay(void) { return player_play; }

void Recorder_RequestStart(void)
{
#ifdef __ANDROID__
    /* The phone keeps its mixer thread (platform_common.c): no replay there yet. */
    notify("Recording not started", "Replays are not on Android yet.", NULL, NULL);
#else
    if (player_play) {
        notify("Recording not started", "A replay was played: File > Stop replay goes back to the title first.",
               NULL, NULL);
    } else if (!recording && !playing) {
        start_asked = 1;
    }
#endif
}

int Recorder_BootRequest(const char *path, char *why, size_t why_size)
{
#ifdef __ANDROID__
    (void)path;
    snprintf(why, why_size, "Replays are not on Android yet.");
    return -1;
#else
    char file[600];
    if (recording || playing || player_play) {
        snprintf(why, why_size, recording ? "Already recording." :
                 playing ? "A replay is playing." : "A replay was played: File > Stop replay goes back to the title first.");
        return -1;
    }
    if (path) {
        if (!ReplayFile_Is(path)) {
            snprintf(why, why_size, "A recording from boot is a .yfmreplay.");
            return -1;
        }
        if (strlen(path) >= sizeof(file)) {
            snprintf(why, why_size, "The path is too long.");
            return -1;
        }
        snprintf(file, sizeof(file), "%s", path);
    } else if (ReplayFile_NewName(file, sizeof(file))) {
        snprintf(why, why_size, "No name could be made for the replay in %s.", Paths_UserDir());
        return -1;
    }
    if (ReplayFile_SetNextRecord(file)) {
        snprintf(why, why_size, "The replay could not be named for the restart in %s.", Paths_UserDir());
        return -1;
    }
    return 0;
#endif
}

int Recorder_BootRestart(char *why, size_t why_size)
{
#ifdef __ANDROID__
    snprintf(why, why_size, "Replays are not on Android yet.");
    return -1;
#else
    /* Does not return when the game restarts: the next start takes the name
     * (Recorder_Init) and records from its first frame. */
    if (Platform_RestartGame() >= 0) return 0;
    ReplayFile_DropNextRecord(); /* the request is taken back: no later start may record from it */
    snprintf(why, why_size, "The game could not restart itself.");
    return -1;
#endif
}

void Recorder_HostAction(const char *what)
{
    if (recording && player_record) {
        char saved[sizeof(zip_path)];
        snprintf(saved, sizeof(saved), "%s", zip_path);
        if (!stop_recording(1)) {
            notify("Recording stopped",
                   "%s is not part of a replay, so the recording ended just before it. The replay is being saved to %s", what,
                   saved);
        }
    } else if (playing && player_play) {
        playing = 0; /* the pads are the player's again, and the game settings */
        release_settings();
        notify("Replay stopped", "%s ended the replay. File > Stop replay goes back to the title.%s", what, after_stop());
    }
}

void Recorder_BeforeRestart(void)
{
    if (recording) Recorder_Stop();
    Recorder_FinishPacking(); /* the restart ends this process, threads and all */
}

int Recorder_TakeNotice(char *title, size_t title_size, char *text, size_t text_size)
{
    packs_ended();
    return NoticeQueue_Take(&notices, title, title_size, text, text_size);
}
