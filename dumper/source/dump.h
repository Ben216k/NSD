// SPDX-License-Identifier: MIT
#pragma once

#include "../../lib/nsd.h"
#include "part.h"

#include <switch.h>

#define MAX_RECORDS 512
#define MAX_CONTENTS 2048
// An update's content that changes nothing is a patch of this size. Its image is the base's.
#define EMPTY_PATCH 66048
// Super Mario Party Jamboree's two programs can't read each other's update, and the original game starts the other from its menu.
#define JAMBOREE 0x0100965017338000ULL     // the original game, which HOME starts
#define JAMBOREE_TV 0x0400965017338001ULL  // the Switch 2 program, which the original game starts

typedef struct {
    NcmContentMetaKey key;
    NcmStorageId storage;
    NsdRecord record;  // what its .cnmt says
    bool left_out;     // a base with holes, or an older update that can't be read
} Record;

typedef struct {
    NsdId id;
    uint64_t size, program;
    uint32_t record;  // in g_records
    uint8_t type, id_offset, attributes;
    uint8_t sections;   // a bit for each section it was found to have
    uint8_t build[32];  // its main module's build ID
    uint8_t *code_info;  // of a program, or NULL if the console has none for it
    bool is_32bit;  // of a program whose code was opened
    bool denied;    // it can only be read while its program runs
    Part *part;     // what the run over its program saved, or NULL
} Content;

extern Record g_records[MAX_RECORDS];
extern Content g_contents[MAX_CONTENTS];
extern uint32_t g_record_count, g_content_count;

// An open content. Its sources read from the console, except the files of its PFS0 sections, which are in memory.
#define MAX_FILES 64
typedef struct {
    NcdInput input;
    FsStorage image;
    bool has_image, holes, denied;
    NsdPfs0Builder pfs0[NSD_MAX_SECTIONS];
    void *files[MAX_FILES];
    uint32_t file_count;
} Opened;

// main.c
void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));   // to the log
void show(const char *fmt, ...) __attribute__((format(printf, 1, 2)));  // to the log and the screen
bool wantsStop(void);
extern u64 g_program;

// content.c
bool consoleOpen(void);
void consoleClose(void);
// Finds the contents of the game hbmenu was opened over. False if it can't be dumped, once it has said why.
bool findContents(void);
// Opens one content. If it can't be read, problem says why.
bool contentOpen(const Content *c, Opened *out, char problem[128]);
// Reads a content's first raw bytes, or all of them if it has fewer.
bool contentPrefix(const Content *c, uint8_t prefix[NSD_PREFIX_SIZE], char problem[128]);
void contentClose(Opened *o);
// For more than one game: the applications that are installed, forgetting what was found of the last one, and reading only the code
// info of a program, which doesn't have to be of the running game.
uint32_t findApplications(u64 *ids, uint32_t most);
void contentsForget(void);
typedef enum { CodeInfo_Read, CodeInfo_NotNeeded, CodeInfo_Failed } CodeInfoResult;
CodeInfoResult codeInfoRead(Content *c, char problem[128]);
// The size of a content's whole RomFS, or 0 if the console doesn't give it.
u64 contentImageSize(const Content *c);
// Whether the program it is of is only in an update. Then it isn't a patch.
bool contentIsNew(const Content *c);
// Whether a content's raw bytes are the ones its ID was made from. It reads all of them.
bool contentOriginal(const Content *c);
// Whether a record is an update, but not the one the game runs with. A cartridge can have one of its own.
bool olderUpdate(uint32_t record);
// The game's name and version, for a file name, and the ID it goes by. The name can be empty.
u64 gameName(char name[128], char version[32]);
// Whether the system can start the game's program with this index.
bool gameStarts(uint8_t program);
const char *contentName(uint8_t type);
const char *recordName(uint8_t type);
extern u64 g_read_ticks, g_read_bytes;

// mods.c
void modFound(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
uint32_t modCount(void);
// The game was started with a mod, and has it until it is closed, even if the mod is turned off meanwhile.
void modRunning(void);
bool modIsRunning(void);
bool modLayout(const NsdSource *romfs);  // whether kaiHEN put a mod's files in it
void modFolder(u64 program);
// Whether kaiHEN gives a program's code info from a file, which an installer took from another game.
bool codeInfoReplaced(u64 program);
void modPatches(const char *module, const u8 build_id[32]);
// Whether a subsdk is one that kaiHEN adds to every game.
bool addedByKaihen(const void *data, size_t size);
// Whether kaiHEN's own module is on the SD card. It is the first that kaiHEN adds, so the ones after it aren't the game's.
bool attachIsThere(void);
// The file a plugin had kaiHEN add as this subsdk, or NULL.
const char *addedByPlugin(const void *data, size_t size);
