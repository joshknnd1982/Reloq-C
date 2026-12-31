/* ReLoq C output module for Speech Dispatcher.
 *
 * Speech Dispatcher owns audio playback. This executable receives the module
 * protocol on standard input, synthesizes with the ReLoq C engine linked into
 * it, and returns 16-bit mono PCM, index marks and events to the server.
 *
 * The main thread only reads the server's commands. A second thread speaks:
 * it opens the engines, loads dictionaries and renders, so that STOP is
 * answered at once. eciStop is the one engine call made from the main thread.
 *
 *   sd_reloq [CONFIGURATION]          what Speech Dispatcher runs
 *   sd_reloq --settings [--system] [SETTING [VALUE]]
 *   sd_reloq --options                the settings, one a line, for programs
 *
 * Settings are read from three files, a later one before an earlier one: the
 * module's configuration, /etc/speech-voices/reloq.conf and
 * ~/.config/speech-voices/reloq.conf. They are looked at before every
 * message, so a change needs no restart.
 *
 * The SSML reader and the punctuation filter for punctuation mode "none" are
 * adapted from OpenEVV's Speech Dispatcher module (speechd/openevv.c,
 * https://github.com/Mudb0y/openevv), MIT License,
 * Copyright (c) 2026 Stanislaw Przedzinkowski. See
 * vendor/openevv61/LICENSE for the full MIT terms.
 *
 * ReLoq C
 * Copyright (C) 2026 Karl Eick and ReLoq C contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#define _XOPEN_SOURCE 700

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <spd_module_main.h>

#include "reloq_eci.h"
#include "reloq_inline_tags.h"
#include "reloq_ssml.h"

enum { PRESET_COUNT = 8, HIGHEST_SAMPLE_RATE = 48000 };

typedef struct {
    int id;
    const char *locale;
    const char *name;
    const char *volumes;    /* how its dictionary files begin */
} Language;

/* The language variants offered by the NVDA add-on. Taiwanese
 * Mandarin (0x60001) is an alias of the Mandarin module in the engine; a
 * request for zh-TW selects Mandarin through the language root. */
static const Language languages[] = {
    { 0x00010000, "en-US", "American English", "ENU" },
    { 0x00010001, "en-GB", "British English", "ENG" },
    { 0x00020000, "es-ES", "Castilian Spanish", "ESP" },
    { 0x00020001, "es-MX", "Latin American Spanish", "ESM" },
    { 0x00030000, "fr-FR", "French", "FRA" },
    { 0x00030001, "fr-CA", "French Canadian", "FRC" },
    { 0x00040000, "de-DE", "German", "DEU" },
    { 0x00050000, "it-IT", "Italian", "ITA" },
    { 0x00060000, "zh-CN", "Mandarin Chinese", "CHS" },
    { 0x00070000, "pt-BR", "Brazilian Portuguese", "PTB" },
    { 0x00080000, "ja-JP", "Japanese", "JPN" },
    { 0x00090000, "fi-FI", "Finnish", "FIN" },
    { 0x000a0000, "ko-KR", "Korean", "KOR" },
    { 0x00120000, "el-GR", "Greek", "ELL" },
    { 0x00130000, "an-ES", "Aragonese", "ARA" },
    { 0x00140000, "ca-ES", "Central Catalan", "CAT" },
};
#define LANGUAGE_COUNT (sizeof(languages) / sizeof(languages[0]))

/* The NVDA add-on's eight shared presets (nvda/_reloq_languages.py). */
typedef struct {
    const char *name;
    int gender, headSize, pitch, inflection, roughness, breathiness, volume;
} Preset;

static const Preset presets[PRESET_COUNT] = {
    { "Reed",    0, 50, 65, 30,  0,  0, 100 },
    { "Shelly",  1, 50, 81, 30,  0, 50, 100 },
    { "Bobby",   1, 22, 93, 35,  0,  0, 100 },
    { "Rocko",   0, 86, 56, 47,  0,  0, 100 },
    { "Glen",    0, 50, 69, 34,  0,  0, 100 },
    { "Sandy",   1, 56, 89, 35,  0, 40, 100 },
    { "Grandma", 1, 45, 68, 30,  3, 40, 100 },
    { "Grandpa", 0, 30, 61, 44, 18, 20, 100 },
};

/* ECI sample-rate codes as the NVDA add-on numbers them. */
static const struct { int hertz, code; } sampleRates[] = {
    { 8000, 0 }, { 11025, 1 }, { 16000, 3 }, { 22050, 2 },
    { 32000, 4 }, { 44100, 5 }, { 48000, 6 },
};

/* The add-on's equalizer presets: bass, middle and treble in decibels. */
static const int equalizerPresets[][3] = {
    { 0, 0, 0 }, { 4, 0, -1 }, { -1, 0, 4 }, { 0, -1, -4 },
};
enum { CUSTOM_EQUALIZER = 4 };

typedef struct {
    int rate;
    int pitch;
    int pitchRange;
    int volume;
    SPDPunctuation punctuation;
    SPDSpelling spelling;
    SPDCapitalLetters capitals;
    SPDVoiceType voiceType;
    char *language;
    char *synthesisVoice;
} ModuleSettings;

typedef struct {
    char *data;
    size_t length;
    size_t capacity;
} TextBuffer;

/* One engine per language. The fields belong to the speaker thread. */
typedef struct {
    ECIHand handle;
    int outputSamples;
    char *dictionaries;         /* the folder that was loaded last */
    uint64_t dictionaryState;   /* what its files looked like */
    int warm;                   /* opened, loaded and used once */
} Engine;

typedef struct {
    char *text;
    SPDMessageType type;
    ModuleSettings settings;
} Message;

/* Written by the main thread. */
static ModuleSettings settings = {
    .rate = 0,
    .pitch = 0,
    .pitchRange = 0,
    .volume = 0,
    .punctuation = SPD_PUNCT_NONE,
    .spelling = SPD_SPELL_OFF,
    .capitals = SPD_CAP_NONE,
    .voiceType = SPD_MALE1,
};
static SPDVoice **speechdVoices;
static int logLevel;
static int available[LANGUAGE_COUNT];

/* Shared by both threads, under stateMutex. */
static pthread_mutex_t stateMutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t stateChanged;
static pthread_t speaker;
static int speakerRunning;
static int speakerStarted;      /* 1 ready, -1 it could not start */
static int closing;
static Message waiting;         /* the next message; no text when there is none */
static int speaking;
static ECIHand activeEngine;    /* rendering now, for eciStop */
static atomic_int messageWaiting, stopRequested, pauseRequested;

/* Used by the speaker thread. */
static Engine engines[LANGUAGE_COUNT];
static size_t currentLanguage = SIZE_MAX;
static ModuleSettings spoken;   /* the settings of the message being spoken */
static short audioFrame[HIGHEST_SAMPLE_RATE / 20];
static int outputRate = 11025;
static char **markNames;
static size_t markCount;
static char *pendingIcon;
static int queuedText;
static int pauseIndexReached;
static int warming;             /* rendering for no one to hear */
static int skipSilence, soundSent;

static pthread_mutex_t logMutex = PTHREAD_MUTEX_INITIALIZER;
static int debugEnabled;        /* by the server's DEBUG command */
static atomic_int debugSetting; /* by the setting Debug */
static FILE *debugFile;

static void debug_log(const char *format, const char *value)
{
    FILE *out;

    pthread_mutex_lock(&logMutex);
    if (debugEnabled || atomic_load(&debugSetting)) {
        out = debugFile ? debugFile : stderr;
        fputs("ReLoq C: ", out);
        fprintf(out, format, value ? value : "");
        fputc('\n', out);
        fflush(out);
    }
    pthread_mutex_unlock(&logMutex);
}

static void warn(const char *format, const char *value)
{
    fputs("ReLoq C: ", stderr);
    fprintf(stderr, format, value ? value : "");
    fputc('\n', stderr);
}

static char *copy_string(const char *value)
{
    char *copy;

    if (!value || strcmp(value, "NULL") == 0)
        return NULL;
    copy = malloc(strlen(value) + 1);
    if (copy)
        strcpy(copy, value);
    return copy;
}

/* The formatted text in new memory, or NULL. */
static char *format_string(const char *format, ...)
{
    va_list arguments, again;
    char *text;
    int length;

    va_start(arguments, format);
    va_copy(again, arguments);
    length = vsnprintf(NULL, 0, format, arguments);
    va_end(arguments);
    text = length < 0 ? NULL : malloc((size_t)length + 1);
    if (text)
        vsnprintf(text, (size_t)length + 1, format, again);
    va_end(again);
    return text;
}

static int buffer_append(TextBuffer *buffer, const char *text, size_t length)
{
    size_t needed = buffer->length + length + 1;

    if (needed > buffer->capacity) {
        size_t capacity = buffer->capacity ? buffer->capacity : 128;
        char *data;

        while (capacity < needed)
            capacity *= 2;
        data = realloc(buffer->data, capacity);
        if (!data)
            return -1;
        buffer->data = data;
        buffer->capacity = capacity;
    }
    memcpy(buffer->data + buffer->length, text, length);
    buffer->length += length;
    buffer->data[buffer->length] = 0;
    return 0;
}

static int parse_number(const char *value, int minimum, int maximum, int *out)
{
    char *end;
    long number;

    errno = 0;
    number = strtol(value, &end, 10);
    if (errno || end == value || *end || number < minimum || number > maximum)
        return -1;
    *out = (int)number;
    return 0;
}

/* ---------------------------------------------------------------------- */
/* Settings                                                                */

enum { OWN_VALUE = INT_MIN };   /* each preset's own */

typedef struct {
    const char *name;
    const char *about;          /* "It is ..." */
    int minimum, maximum, initial;
    const char *const *words;   /* the names of the values from minimum on */
    int file;                   /* a folder: dictionaryDirectory holds it */
    int value;
} Option;

static const char *const yesNo[] = { "no", "yes" };
static const char *const rateWords[] = {
    "8000", "11025", "16000", "22050", "32000", "44100", "48000"
};
static const char *const pauseWords[] = { "never", "end", "always" };
static const char *const timingWords[] = { "auto", "1", "5" };
static const char *const languageTimingWords[] = { "general", "1", "5" };
static const char *const equalizerWords[] = {
    "balanced", "warm", "bright", "smooth", "custom"
};

#define NUMBER(name, about, minimum, maximum, initial) \
    { name, about, minimum, maximum, initial, NULL, 0, initial }
#define WORDS(name, about, list, initial) \
    { name, about, 0, (int)(sizeof(list) / sizeof((list)[0])) - 1, initial, \
      list, 0, initial }
#define SWITCH(name, about, initial) WORDS(name, about, yesNo, initial)
#define FOLDER(name, about) { name, about, 0, 0, 0, NULL, 1, 0 }
#define FILTER(number, frequency) \
    SWITCH("EqualizerFilter" number, \
           "whether filter " number " of the equalizer is on", 0), \
    NUMBER("EqualizerFilter" number "Frequency", \
           "the middle of filter " number " in hertz", 1, 24000, frequency), \
    NUMBER("EqualizerFilter" number "Gain", \
           "how much louder filter " number " makes that part of the sound, " \
           "in decibels", -12, 12, 0), \
    NUMBER("EqualizerFilter" number "Width", \
           "how wide filter " number " is, in percent of an octave", 10, 400, 100)
#define TIMING(locale, name) \
    WORDS("AcousticTiming-" locale, "the timing for " name \
          "; general follows AcousticTiming", languageTimingWords, 0)

enum {
    OPTION_SAMPLE_RATE, OPTION_HEAD_SIZE, OPTION_ROUGHNESS, OPTION_BREATHINESS,
    OPTION_INFLECTION, OPTION_RATE_WPM, OPTION_RATE_BOOST, OPTION_PITCH_HERTZ,
    OPTION_CAPITAL_PITCH, OPTION_DECLINATION, OPTION_PAUSE_MODE,
    OPTION_QUESTIONS, OPTION_PHRASES, OPTION_MELLOW, OPTION_COMMUNITY,
    OPTION_DIRECTORY, OPTION_ABBREVIATIONS, OPTION_SEGMENTATION, OPTION_CAMEL,
    OPTION_CAMEL_PRIORITY, OPTION_TAGS, OPTION_IGNORE_SSML, OPTION_SYMBOLS,
    OPTION_EMOJI, OPTION_EQUALIZER, OPTION_EQUALIZER_PRESET,
    OPTION_EQUALIZER_BANDS,
    OPTION_FILTERS = OPTION_EQUALIZER_BANDS + 3,
    OPTION_TIMING = OPTION_FILTERS
                  + RELOQ_ECI_EQ_FILTER_COUNT * RELOQ_ECI_EQ_FILTER_STRIDE,
    OPTION_LANGUAGE_TIMING,
    OPTION_DEBUG = OPTION_LANGUAGE_TIMING + 16,
    OPTION_COUNT
};

/* In the order of the enumeration. The names, meanings, ranges and defaults
 * are those of the NVDA add-on; RateBoost is on, as it always was here. */
static Option options[] = {
    WORDS("SampleRate", "the number of samples a second; 11025 is the classic "
          "sound, and more is clearer", rateWords, 1),
    NUMBER("HeadSize", "the size of the speaker's head; a bigger one sounds "
           "deeper", 0, 100, OWN_VALUE),
    NUMBER("Roughness", "how rough the voice is", 0, 100, OWN_VALUE),
    NUMBER("Breathiness", "how much breath is heard in the voice", 0, 100,
           OWN_VALUE),
    NUMBER("Inflection", "how much the voice goes up and down; 0 is flat",
           0, 100, OWN_VALUE),
    NUMBER("RateWPM", "a fixed rate in words per minute; 0 follows the screen "
           "reader", 0, 6000, 0),
    SWITCH("RateBoost", "whether the screen reader's fastest rate is 250 "
           "instead of 150", 1),
    NUMBER("PitchHertz", "a fixed pitch in hertz; 0 follows the screen reader",
           0, 24000, 0),
    NUMBER("CapitalPitchChange", "how much higher a capital letter is, when "
           "the screen reader asks for that", 0, 100, 20),
    NUMBER("PitchDeclination", "how far the pitch may fall during a phrase, "
           "in percent", 0, 100, 100),
    WORDS("PauseMode", "when pauses are shortened; end is only at the end of "
          "a message", pauseWords, 0),
    SWITCH("OriginalQuestions", "whether questions have the melody of the "
           "original Eloquence, in German and American English", 0),
    SWITCH("PhrasePrediction", "whether long sentences get pauses between "
           "their phrases", 0),
    SWITCH("MellowMode", "a softer voice, at a SampleRate of 16000 or more", 0),
    SWITCH("CommunityDictionaries", "whether the community's pronunciation "
           "dictionaries for American English and German are used", 0),
    FOLDER("DictionaryDirectory", "a folder with your own pronunciation "
           "dictionaries, used instead of the community's"),
    SWITCH("AbbreviationDictionary", "whether abbreviations are read out in "
           "full", 1),
    SWITCH("WordSegmentation", "whether unknown English words that consist of "
           "two words are split", 0),
    SWITCH("CamelCase", "whether words such as fileName are split at the "
           "capital letter", 0),
    SWITCH("CamelDictionaryPriority", "whether a dictionary's entry for such a "
           "whole word comes before splitting it", 1),
    SWITCH("VoiceTags", "whether ECI tags in the text are obeyed, such as "
           "`vb80 for a pitch of 80", 0),
    SWITCH("IgnoreSSML", "whether SSML tags written in the text are left out", 0),
    SWITCH("SmartSymbols", "whether repeated signs are counted", 0),
    SWITCH("SmartEmoji", "whether repeated emoji are counted", 0),
    SWITCH("Equalizer", "whether the equalizer is on", 0),
    WORDS("EqualizerPreset", "the sound of the equalizer; custom uses "
          "EqualizerBass, EqualizerMid and EqualizerTreble", equalizerWords, 0),
    NUMBER("EqualizerBass", "how much louder the low sounds are, in decibels",
           -12, 12, 0),
    NUMBER("EqualizerMid", "how much louder the middle sounds are, in decibels",
           -12, 12, 0),
    NUMBER("EqualizerTreble", "how much louder the high sounds are, in decibels",
           -12, 12, 0),
    FILTER("1", 125),
    FILTER("2", 500),
    FILTER("3", 1200),
    FILTER("4", 3000),
    FILTER("5", 6000),
    WORDS("AcousticTiming", "the timing of the sounds in milliseconds; 5 is "
          "the original Eloquence, and auto uses it for Castilian Spanish, "
          "Greek, Aragonese and Central Catalan", timingWords, 0),
    TIMING("en-US", "American English"),
    TIMING("en-GB", "British English"),
    TIMING("es-ES", "Castilian Spanish"),
    TIMING("es-MX", "Latin American Spanish"),
    TIMING("fr-FR", "French"),
    TIMING("fr-CA", "French Canadian"),
    TIMING("de-DE", "German"),
    TIMING("it-IT", "Italian"),
    TIMING("zh-CN", "Mandarin Chinese"),
    TIMING("pt-BR", "Brazilian Portuguese"),
    TIMING("ja-JP", "Japanese"),
    TIMING("fi-FI", "Finnish"),
    TIMING("ko-KR", "Korean"),
    TIMING("el-GR", "Greek"),
    TIMING("an-ES", "Aragonese"),
    TIMING("ca-ES", "Central Catalan"),
    SWITCH("Debug", "whether messages for finding faults go to Speech "
           "Dispatcher's log", 0),
};
_Static_assert(sizeof(options) / sizeof(options[0]) == OPTION_COUNT,
               "the options and their enumeration differ");
_Static_assert(OPTION_DEBUG - OPTION_LANGUAGE_TIMING == (int)LANGUAGE_COUNT,
               "every language has its timing");

static char *moduleConfiguration;   /* the file named on the command line */
static char *dictionaryDirectory;   /* the setting DictionaryDirectory */

static Option *find_option(const char *name)
{
    size_t i;

    for (i = 0; i < OPTION_COUNT; i++)
        if (!strcasecmp(options[i].name, name))
            return &options[i];
    return NULL;
}

/* The words of an option: "a, b or c". */
static void append_words(TextBuffer *buffer, const Option *option)
{
    int i, last = option->maximum - option->minimum;

    for (i = 0; i <= last; i++) {
        if (i)
            buffer_append(buffer, i == last ? " or " : ", ", i == last ? 4 : 2);
        buffer_append(buffer, option->words[i], strlen(option->words[i]));
    }
}

/* Whether the text is a value of the option. If not, what is allowed. */
static char *parse_option(const Option *option, const char *text, int *value)
{
    TextBuffer allowed = { 0 };
    char *message;
    int i;

    *value = option->initial;
    if (!strcasecmp(text, "default")
        || (option->initial == OWN_VALUE && !strcasecmp(text, "own")))
        return NULL;
    if (option->words) {
        for (i = option->minimum; i <= option->maximum; i++)
            if (!strcasecmp(text, option->words[i - option->minimum])) {
                *value = i;
                return NULL;
            }
        if (option->words == yesNo) {
            if (!strcasecmp(text, "on") || !strcasecmp(text, "true")) {
                *value = 1;
                return NULL;
            }
            if (!strcasecmp(text, "off") || !strcasecmp(text, "false")) {
                *value = 0;
                return NULL;
            }
        }
        /* The numbers these had in earlier configuration files. */
        if ((option->words == yesNo || option->words == pauseWords)
            && parse_number(text, option->minimum, option->maximum, value) == 0)
            return NULL;
        append_words(&allowed, option);
        message = format_string("%s can be %s", option->name,
                                allowed.data ? allowed.data : "");
        free(allowed.data);
        return message;
    }
    if (parse_number(text, option->minimum, option->maximum, value) == 0)
        return NULL;
    return format_string("%s can be a number from %d to %d%s", option->name,
                         option->minimum, option->maximum,
                         option->initial == OWN_VALUE
                             ? ", or default for each voice's own" : "");
}

/* "Name value" or "Name = value"; 0 for a comment or an empty line. */
static int split_line(char *line, char **name, char **value)
{
    char *end;

    while (isspace((unsigned char)*line))
        line++;
    if (!*line || *line == '#')
        return 0;
    *name = line;
    while (*line && !isspace((unsigned char)*line) && *line != '=')
        line++;
    end = line;
    while (isspace((unsigned char)*line) || *line == '=')
        line++;
    *end = 0;
    *value = line;
    end = line + strlen(line);
    while (end > line && isspace((unsigned char)end[-1]))
        *--end = 0;
    if (end - line >= 2 && *line == '"' && end[-1] == '"') {
        end[-1] = 0;
        ++*value;
    }
    return 1;
}

static char *read_file(const char *path)
{
    TextBuffer contents = { 0 };
    char block[4096];
    size_t length;
    FILE *file = fopen(path, "r");

    if (!file)
        return NULL;
    buffer_append(&contents, "", 0);
    while ((length = fread(block, 1, sizeof(block), file)) > 0)
        if (buffer_append(&contents, block, length) != 0)
            break;
    fclose(file);
    return contents.data;
}

/* A folder in the place the XDG variable names, or under the home folder. */
static char *personal_path(const char *variable, const char *otherwise,
                           const char *rest)
{
    const char *base = getenv(variable);
    const char *home = getenv("HOME");

    if (base && *base == '/')
        return format_string("%s%s", base, rest);
    return format_string("%s%s%s", home ? home : "", otherwise, rest);
}

enum { FILE_MODULE, FILE_EVERYBODY, FILE_PERSONAL, FILE_COUNT };

static const char *settings_path(int which)
{
    static char *personal;

    if (which == FILE_MODULE)
        return moduleConfiguration;
    if (which == FILE_EVERYBODY)
        return "/etc/speech-voices/reloq.conf";
    if (!personal)
        personal = personal_path("XDG_CONFIG_HOME", "/.config",
                                 "/speech-voices/reloq.conf");
    return personal;
}

static void read_settings_file(const char *path, int *declinationNamed)
{
    char *contents = read_file(path);
    char *line, *rest = NULL, *name, *value, *problem, *where;

    for (line = contents ? strtok_r(contents, "\n", &rest) : NULL; line;
         line = strtok_r(NULL, "\n", &rest)) {
        Option *option;
        int number;

        if (!split_line(line, &name, &value))
            continue;
        /* An invalid line is reported and ignored: refusing the whole file
         * would leave the listener with no voice over one setting. */
        if (!strcasecmp(name, "ReducedPitchDeclination")) {
            /* The earlier switch, unless the percentage is given too. */
            if (parse_number(value, 0, 1, &number) != 0)
                warn("ignoring ReducedPitchDeclination %s; use 0 or 1", value);
            else if (!*declinationNamed)
                options[OPTION_DECLINATION].value = number ? 4 : 100;
            continue;
        }
        option = find_option(name);
        if (!option) {
            where = format_string("%s in %s", name, path);
            warn("ignoring the unknown setting %s", where);
            free(where);
            continue;
        }
        if (option->file) {
            free(dictionaryDirectory);
            dictionaryDirectory = !*value || !strcasecmp(value, "none")
                               || !strcasecmp(value, "default")
                                ? NULL : strdup(value);
            continue;
        }
        problem = parse_option(option, value, &number);
        if (problem) {
            where = format_string("%s %s in %s: %s", name, value, path, problem);
            warn("ignoring %s", where);
            free(where);
            free(problem);
            continue;
        }
        option->value = number;
        if (option == &options[OPTION_DECLINATION])
            *declinationNamed = 1;
    }
    free(contents);
}

/* Read the settings again when one of the files has changed; 1 if so. */
static int read_settings(void)
{
    static struct {
        dev_t device;
        ino_t inode;
        off_t size;
        struct timespec modified;
        int present;
    } seen[FILE_COUNT];
    static int before;
    int which, changed = !before, declinationNamed = 0;
    size_t i;

    before = 1;
    for (which = 0; which < FILE_COUNT; which++) {
        const char *path = settings_path(which);
        struct stat status;
        int present = path && stat(path, &status) == 0;

        if (present != seen[which].present
            || (present && (status.st_dev != seen[which].device
                            || status.st_ino != seen[which].inode
                            || status.st_size != seen[which].size
                            || status.st_mtim.tv_sec != seen[which].modified.tv_sec
                            || status.st_mtim.tv_nsec != seen[which].modified.tv_nsec)))
            changed = 1;
        seen[which].present = present;
        if (present) {
            seen[which].device = status.st_dev;
            seen[which].inode = status.st_ino;
            seen[which].size = status.st_size;
            seen[which].modified = status.st_mtim;
        }
    }
    if (!changed)
        return 0;
    for (i = 0; i < OPTION_COUNT; i++)
        options[i].value = options[i].initial;
    free(dictionaryDirectory);
    dictionaryDirectory = NULL;
    for (which = 0; which < FILE_COUNT; which++)
        if (seen[which].present)
            read_settings_file(settings_path(which), &declinationNamed);
    atomic_store(&debugSetting, options[OPTION_DEBUG].value);
    return 1;
}

/* ---------------------------------------------------------------------- */
/* Pronunciation dictionaries                                              */

static const char *const volumeNames[] = { "main.dic", "Root.dic", "abbr.dic" };
enum { VOLUME_COUNT = 3 };

/* Add what a file looks like now to the state; 0 when there is none. */
static int add_file_state(const char *folder, const char *prefix,
                          const char *name, uint64_t *state)
{
    char *path = format_string("%s/%s%s", folder, prefix, name);
    struct stat status;
    int present = path && stat(path, &status) == 0 && S_ISREG(status.st_mode);

    if (present) {
        const uint64_t values[] = {
            (uint64_t)status.st_dev, (uint64_t)status.st_ino,
            (uint64_t)status.st_size, (uint64_t)status.st_mtim.tv_sec,
            (uint64_t)status.st_mtim.tv_nsec
        };
        size_t i;

        for (i = 0; i < sizeof(values) / sizeof(values[0]); i++)
            *state = (*state ^ values[i]) * UINT64_C(1099511628211);
    }
    free(path);
    return present;
}

/* The updater atomically replaces its marker after all verified volumes have
 * been installed. Without a marker the volumes themselves are watched. */
static uint64_t dictionary_state(const char *folder, const char *prefix)
{
    uint64_t state = UINT64_C(14695981039346656037);
    int i;

    if (add_file_state(folder, "", ".reloq-community-baseline.json", &state))
        return state;
    for (i = 0; i < VOLUME_COUNT; i++) {
        state += (uint64_t)i;
        add_file_state(folder, prefix, volumeNames[i], &state);
        /* English words in other languages have English dictionaries. */
        if (strcmp(prefix, "ENU"))
            add_file_state(folder, "ENU", volumeNames[i], &state);
    }
    return state;
}

static int holds_dictionaries(const char *folder)
{
    uint64_t state = 0;
    size_t language;
    int i;

    for (language = 0; language < LANGUAGE_COUNT; language++)
        for (i = 0; i < VOLUME_COUNT; i++)
            if (add_file_state(folder, languages[language].volumes,
                               volumeNames[i], &state))
                return 1;
    return 0;
}

/* share/reloq-c/dictionaries under the prefix this program is installed in,
 * wherever below it the program is. */
static const char *community_folder(void)
{
    static const char *const places[] = {
        "/../share", "/../../share", "/../../../share"
    };
    static const char rest[] = "/reloq-c/dictionaries";
    static char *found;
    char program[4096];
    ssize_t length;
    size_t i;

    if (found)
        return found;
    length = readlink("/proc/self/exe", program, sizeof(program) - 1);
    if (length > 0) {
        char *slash;

        program[length] = 0;
        slash = strrchr(program, '/');
        if (slash)
            *slash = 0;
        for (i = 0; !found && i < sizeof(places) / sizeof(places[0]); i++) {
            found = format_string("%s%s%s", program, places[i], rest);
            if (found && !holds_dictionaries(found)) {
                free(found);
                found = NULL;
            }
        }
    }
    /* The installer in linux/ puts the module with Speech Dispatcher's own
     * and the dictionaries with the person's or the computer's local data. */
    for (i = 0; !found && i < 2; i++) {
        found = i ? format_string("/usr/local/share%s", rest)
                  : personal_path("XDG_DATA_HOME", "/.local/share", rest);
        if (found && !holds_dictionaries(found)) {
            free(found);
            found = NULL;
        }
    }
    return found;
}

static const char *dictionary_folder(void)
{
    if (dictionaryDirectory)
        return dictionaryDirectory;
    return options[OPTION_COMMUNITY].value ? community_folder() : NULL;
}

/* ---------------------------------------------------------------------- */
/* Languages and voices                                                    */

/* Whether two locale spellings are equal, treating '_' as '-' and ignoring
 * case: Speech Dispatcher clients send en, en-us, en_US and EN-US alike. */
static int locale_equal(const char *a, const char *b, size_t length)
{
    size_t i;

    for (i = 0; i < length; i++) {
        char x = a[i] == '_' ? '-' : a[i];
        char y = b[i] == '_' ? '-' : b[i];

        if (tolower((unsigned char)x) != tolower((unsigned char)y))
            return 0;
        if (!x)
            return 1;
    }
    return 1;
}

static size_t language_for(const char *requested)
{
    size_t i, root;

    if (!requested || !*requested)
        return SIZE_MAX;
    for (i = 0; i < LANGUAGE_COUNT; i++)
        if (available[i] && locale_equal(requested, languages[i].locale,
                                         strlen(languages[i].locale) + 1))
            return i;
    root = strcspn(requested, "-_");
    if (root == 0)
        return SIZE_MAX;
    /* A regional request with no exact variant, or a bare language, keeps
     * the current variant of that language when there is one. */
    if (currentLanguage < LANGUAGE_COUNT
        && strcspn(languages[currentLanguage].locale, "-") == root
        && locale_equal(requested, languages[currentLanguage].locale, root))
        return currentLanguage;
    for (i = 0; i < LANGUAGE_COUNT; i++)
        if (available[i] && strcspn(languages[i].locale, "-") == root
            && locale_equal(requested, languages[i].locale, root))
            return i;
    return SIZE_MAX;
}

static size_t default_language(void)
{
    size_t i;

    for (i = 0; i < LANGUAGE_COUNT; i++)
        if (available[i])
            return i;
    return SIZE_MAX;
}

/* A voice is named "<Preset> (<Language>)", for example "Reed (German)".
 * The name is unique across languages and reads well in a voice list. */
static int voice_name_matches(const char *requested, size_t language,
                              size_t preset)
{
    size_t nameLength = strlen(presets[preset].name);
    const char *rest;

    if (strncasecmp(requested, presets[preset].name, nameLength))
        return 0;
    rest = requested + nameLength;
    if (rest[0] != ' ' || rest[1] != '(')
        return 0;
    rest += 2;
    nameLength = strlen(languages[language].name);
    return !strncasecmp(rest, languages[language].name, nameLength)
        && rest[nameLength] == ')' && rest[nameLength + 1] == 0;
}

static int find_voice(const char *requested, size_t *language, size_t *preset)
{
    size_t i, j;

    if (!requested)
        return 0;
    for (i = 0; i < LANGUAGE_COUNT; i++) {
        if (!available[i])
            continue;
        for (j = 0; j < PRESET_COUNT; j++)
            if (voice_name_matches(requested, i, j)) {
                *language = i;
                *preset = j;
                return 1;
            }
    }
    return 0;
}

static size_t requested_language(void)
{
    size_t language, preset;

    if (find_voice(spoken.synthesisVoice, &language, &preset))
        return language;
    language = language_for(spoken.language);
    if (language < LANGUAGE_COUNT)
        return language;
    if (currentLanguage < LANGUAGE_COUNT)
        return currentLanguage;
    return default_language();
}

static size_t requested_preset(void)
{
    size_t language, preset;

    if (find_voice(spoken.synthesisVoice, &language, &preset))
        return preset;
    if (spoken.synthesisVoice) {
        /* A bare preset name selects it in the requested language. */
        for (preset = 0; preset < PRESET_COUNT; preset++)
            if (!strcasecmp(spoken.synthesisVoice, presets[preset].name))
                return preset;
    }
    switch (spoken.voiceType) {
    case SPD_MALE2: return 3;          /* Rocko */
    case SPD_MALE3: return 4;          /* Glen */
    case SPD_FEMALE1: return 1;        /* Shelly */
    case SPD_FEMALE2: return 5;        /* Sandy */
    case SPD_FEMALE3: return 6;        /* Grandma */
    case SPD_CHILD_MALE:
    case SPD_CHILD_FEMALE: return 2;   /* Bobby */
    case SPD_MALE1:
    default: return 0;                 /* Reed */
    }
}

/* Speech Dispatcher sends -100..100 with 0 as the voice's normal value. */
static int relative_value(int requested, int baseline, int maximum)
{
    if (requested < 0)
        return (requested + 100) * baseline / 100;
    return baseline + requested * (maximum - baseline) / 100;
}

/* -100..0 covers ECI speed 0..50 and 0..100 covers 50..250, the same upper
 * limit as the NVDA add-on's rate boost, or 50..150, the add-on's limit
 * without it. 0 is the engine's normal speed. */
static int native_speed(int requested)
{
    if (requested < 0)
        return 50 + requested / 2;
    return 50 + requested * (options[OPTION_RATE_BOOST].value ? 2 : 1);
}

static int set_param(ECIHand handle, int parameter, int value)
{
    return eciSetParam(handle, parameter, value) >= 0;
}

/* ---------------------------------------------------------------------- */
/* Engine                                                                  */

/* One block of sound for the server, with the escapes the protocol wants
 * for a line feed and for the escape itself. module_tts_output_server would
 * read commands here, which is the main thread's work. */
static void send_audio(const short *samples, int count)
{
    enum { HEADER = 256 };
    static unsigned char block[HEADER + 4 * (HIGHEST_SAMPLE_RATE / 20) + 16];
    static const char trailer[] = "\n705 AUDIO\n";
    const uint16_t endianProbe = 1;
    const unsigned char *bytes = (const unsigned char *)samples;
    size_t length, i;

    length = (size_t)snprintf((char *)block, HEADER,
        "705-bits=16\n705-num_channels=1\n705-sample_rate=%d\n"
        "705-num_samples=%d\n705-big_endian=%d\n705-AUDIO", outputRate, count,
        *(const unsigned char *)&endianProbe ? (int)SPD_AUDIO_LE
                                             : (int)SPD_AUDIO_BE);
    block[length++] = 0;
    for (i = 0; i < 2 * (size_t)count; i++) {
        if (bytes[i] == '\n' || bytes[i] == 0x7d) {
            block[length++] = 0x7d;
            block[length++] = bytes[i] ^ 0x20;
        } else {
            block[length++] = bytes[i];
        }
    }
    memcpy(block + length, trailer, sizeof(trailer) - 1);
    length += sizeof(trailer) - 1;
    pthread_mutex_lock(&module_stdout_mutex);
    if (!atomic_load(&stopRequested)
        && (fwrite(block, 1, length, stdout) != length || fflush(stdout) != 0))
        atomic_store(&stopRequested, 1);    /* no one is listening */
    pthread_mutex_unlock(&module_stdout_mutex);
}

static int ECICALL on_message(ECIHand handle, int message, int parameter,
                              void *data)
{
    (void)handle;
    (void)data;

    if (warming)
        return atomic_load(&messageWaiting) ? eciDataAbort : eciDataProcessed;
    if (atomic_load(&stopRequested) || pauseIndexReached)
        return eciDataAbort;
    if (message == eciWaveformBuffer && parameter > 0) {
        const short *samples = audioFrame;
        int count = parameter;

        /* The silence before the first sound only delays it. */
        while (skipSilence && !soundSent && count > 0 && !*samples) {
            samples++;
            count--;
        }
        if (count > 0) {
            soundSent = 1;
            /* After PAUSE only the place where it takes effect matters. */
            if (!atomic_load(&pauseRequested))
                send_audio(samples, count);
        }
    } else if (message == eciIndexReply && parameter > 0
               && (size_t)parameter <= markCount) {
        const char *name = markNames[parameter - 1];

        if (!name) {
            module_report_icon("capital");
        } else {
            module_report_index_mark(name);
            if (atomic_load(&pauseRequested) && !strncmp(name, "__spd_", 6)) {
                pauseIndexReached = 1;
                return eciDataAbort;
            }
        }
    }
    return eciDataProcessed;
}

/* Load, change or unload the dictionaries of an engine, when the setting or
 * the files have changed. */
static void load_dictionaries(size_t language)
{
    Engine *engine = &engines[language];
    const char *folder = dictionary_folder();
    uint64_t state = folder
        ? dictionary_state(folder, languages[language].volumes) : 0;
    int same = folder && engine->dictionaries
        ? !strcmp(folder, engine->dictionaries)
        : !folder && !engine->dictionaries;

    if (same && state == engine->dictionaryState)
        return;
    if (!folder) {
        eciSetDictionaryPath(engine->handle, NULL);
    } else if (!eciSetDictionaryPath(engine->handle, folder)) {
        static char *warned;

        if (same) {
            warn("updated dictionaries in %s could not be loaded; retaining the previous set",
                 folder);
        } else {
            if (engine->dictionaries)
                eciSetDictionaryPath(engine->handle, NULL);
            /* Once is enough for sixteen languages. */
            if (!warned || strcmp(warned, folder)) {
                warn("dictionaries in %s could not be loaded; speaking without them",
                     folder);
                free(warned);
                warned = strdup(folder);
            }
        }
    }
    free(engine->dictionaries);
    engine->dictionaries = folder ? strdup(folder) : NULL;
    engine->dictionaryState = state;
}

/* The settings that do not depend on the voice. An engine keeps the result
 * of a value it already has, so this takes well under a tenth of a
 * millisecond; a message with ECI tags may have changed any of them. */
static int apply_options(size_t language)
{
    static const struct { int parameter, option; } direct[] = {
        { RELOQ_ECI_PHRASE_PREDICTION, OPTION_PHRASES },
        { RELOQ_ECI_ORIGINAL_QUESTIONS, OPTION_QUESTIONS },
        { RELOQ_ECI_PITCH_DECLINATION, OPTION_DECLINATION },
        { RELOQ_ECI_MELLOW_MODE, OPTION_MELLOW },
        { RELOQ_ECI_PAUSE_MODE, OPTION_PAUSE_MODE },
        { RELOQ_ECI_WORD_SEGMENTATION, OPTION_SEGMENTATION },
        { RELOQ_ECI_CAMEL_CASE, OPTION_CAMEL },
        { RELOQ_ECI_PROCESS_TAGS, OPTION_TAGS },
    };
    Engine *engine = &engines[language];
    ECIHand handle = engine->handle;
    int rate = options[OPTION_SAMPLE_RATE].value;
    int samples = sampleRates[rate].hertz / 20;
    int timing = options[OPTION_LANGUAGE_TIMING + (int)language].value;
    int equalizer = options[OPTION_EQUALIZER].value;
    int preset = options[OPTION_EQUALIZER_PRESET].value;
    size_t i;
    int band, filter;

    /* About 50 ms at most in one callback; the engine starts with 10. */
    if (engine->outputSamples != samples) {
        if (eciSetOutputBuffer(handle, samples, audioFrame) <= 0)
            return 0;
        engine->outputSamples = samples;
    }
    /* Engine: 0 is 1 ms, 1 is 5 ms and 2 chooses for each language. */
    timing = timing ? timing - 1 : (options[OPTION_TIMING].value + 2) % 3;
    if (!set_param(handle, RELOQ_ECI_SAMPLE_RATE, sampleRates[rate].code)
        || !set_param(handle, RELOQ_ECI_DICTIONARY,
                      !options[OPTION_ABBREVIATIONS].value)
        || !set_param(handle, RELOQ_ECI_REPEAT_COUNTS,
                      options[OPTION_SYMBOLS].value
                      | (options[OPTION_EMOJI].value << 1))
        || !set_param(handle, RELOQ_ECI_CAMEL_IGNORE_DICTIONARY,
                      !options[OPTION_CAMEL_PRIORITY].value)
        || !set_param(handle, RELOQ_ECI_ORIGINAL_ACOUSTIC_CLOCK, timing)
        || !set_param(handle, RELOQ_ECI_PITCH_GLIDE_MS, 0))
        return 0;
    for (i = 0; i < sizeof(direct) / sizeof(direct[0]); i++)
        if (!set_param(handle, direct[i].parameter,
                       options[direct[i].option].value))
            return 0;
    for (band = 0; band < 3; band++) {
        int gain = !equalizer ? 0
                 : preset == CUSTOM_EQUALIZER
                 ? options[OPTION_EQUALIZER_BANDS + band].value
                 : equalizerPresets[preset][band];

        if (!set_param(handle, RELOQ_ECI_EQ_LOW + band, gain + 12))
            return 0;
    }
    for (filter = 0; filter < RELOQ_ECI_EQ_FILTER_COUNT; filter++) {
        int first = filter * RELOQ_ECI_EQ_FILTER_STRIDE;
        const Option *option = &options[OPTION_FILTERS + first];

        if (!set_param(handle, RELOQ_ECI_EQ_FILTER_BASE + first,
                       equalizer && option[0].value)
            || !set_param(handle, RELOQ_ECI_EQ_FILTER_BASE + first + 1,
                          option[1].value)
            || !set_param(handle, RELOQ_ECI_EQ_FILTER_BASE + first + 2,
                          option[2].value + 12)
            || !set_param(handle, RELOQ_ECI_EQ_FILTER_BASE + first + 3,
                          option[3].value))
            return 0;
    }
    return 1;
}

/* The engine of a language, with the present settings and dictionaries. */
static ECIHand prepare_engine(size_t language)
{
    Engine *engine = &engines[language];

    if (!engine->handle) {
        engine->handle = eciNewEx(languages[language].id);
        if (!engine->handle)
            return NULL;
        eciRegisterCallback(engine->handle, on_message, NULL);
        if (!set_param(engine->handle, RELOQ_ECI_VOICE_MODE,
                       RELOQ_ECI_VOICE_GENERIC)) {
            eciDelete(engine->handle);
            engine->handle = NULL;
            return NULL;
        }
        debug_log("opened %s", languages[language].locale);
    }
    if (!apply_options(language))
        return NULL;
    load_dictionaries(language);
    return engine->handle;
}

/* The first words in a language take 10 to 30 ms longer than later ones.
 * Speak one that no one hears, so that a message need not wait for it. */
static void warm_engine(size_t language)
{
    ECIHand handle = prepare_engine(language);

    engines[language].warm = 1;
    if (!handle)
        return;
    warming = 1;
    if (eciAddTextUtf8(handle, "a", 1, 0)) {
        eciSynthesize(handle);
        eciSynchronize(handle);
    }
    eciClearInput(handle);
    warming = 0;
}

static size_t cold_language(void)
{
    size_t i;

    for (i = 0; i < LANGUAGE_COUNT; i++)
        if (available[i] && !engines[i].warm)
            return i;
    return SIZE_MAX;
}

/* A fixed pitch in hertz. A capital letter is as much higher as on the
 * engine's own scale, by the add-on's measure of that scale. Half of the
 * sample rate is the highest pitch there can be; the engine is silent when
 * it is asked for much more. */
static int set_pitch_hertz(ECIHand handle, int baseline, int pitch)
{
    double hertz = options[OPTION_PITCH_HERTZ].value;
    double highest = outputRate / 2;
    int result;

    if (pitch != baseline)
        hertz *= (35.11023877 + 4.889761232 * exp2(.06306456 * pitch))
               / (35.11023877 + 4.889761232 * exp2(.06306456 * baseline));
    if (hertz > highest)
        hertz = highest;
    if (!set_param(handle, RELOQ_ECI_REAL_WORLD_UNITS, 1))
        return 0;
    result = eciSetVoiceParam(handle, 0, eciPitchBaseline, (int)(hertz + .5));
    return set_param(handle, RELOQ_ECI_REAL_WORLD_UNITS, 0) && result >= 0;
}

static int own_or(int option, int own)
{
    return options[option].value == OWN_VALUE ? own : options[option].value;
}

static ECIHand configure_engine(int capitalLetter)
{
    size_t language = requested_language();
    const Preset *preset = &presets[requested_preset()];
    ECIHand handle;
    int baseline, pitch;

    if (language >= LANGUAGE_COUNT || !(handle = prepare_engine(language)))
        return NULL;
    engines[language].warm = 1;
    currentLanguage = language;
    outputRate = sampleRates[options[OPTION_SAMPLE_RATE].value].hertz;
    pitch = baseline = relative_value(spoken.pitch, preset->pitch, 100);
    if (capitalLetter && spoken.capitals == SPD_CAP_SPELL)
        pitch = pitch + options[OPTION_CAPITAL_PITCH].value > 100
              ? 100 : pitch + options[OPTION_CAPITAL_PITCH].value;
    if (!set_param(handle, RELOQ_ECI_GENDER, preset->gender)
        || !set_param(handle, RELOQ_ECI_HEAD_SIZE,
                      own_or(OPTION_HEAD_SIZE, preset->headSize))
        || !set_param(handle, RELOQ_ECI_ROUGHNESS,
                      own_or(OPTION_ROUGHNESS, preset->roughness))
        || !set_param(handle, RELOQ_ECI_BREATHINESS,
                      own_or(OPTION_BREATHINESS, preset->breathiness))
        || !set_param(handle, RELOQ_ECI_NATIVE_PITCH, pitch)
        || !set_param(handle, RELOQ_ECI_NATIVE_INFLECTION,
                      relative_value(spoken.pitchRange,
                                     own_or(OPTION_INFLECTION, preset->inflection),
                                     100))
        || !set_param(handle, RELOQ_ECI_NATIVE_VOLUME,
                      relative_value(spoken.volume, preset->volume, 100))
        || !set_param(handle, RELOQ_ECI_NATIVE_SPEED, native_speed(spoken.rate))
        || !set_param(handle, RELOQ_ECI_NATIVE_WPM, options[OPTION_RATE_WPM].value)
        || (options[OPTION_PITCH_HERTZ].value
            && !set_pitch_hertz(handle, baseline, pitch)))
        return NULL;
    return handle;
}

/* ---------------------------------------------------------------------- */
/* Text                                                                    */

static void clear_marks(void)
{
    size_t i;

    for (i = 0; i < markCount; i++)
        free(markNames[i]);
    free(markNames);
    markNames = NULL;
    markCount = 0;
}

static int add_mark(ECIHand handle, const char *name, size_t length)
{
    char **names;
    char *copy = NULL;

    if (markCount >= (size_t)INT32_MAX)
        return -1;
    if (name) {
        copy = malloc(length + 1);
        if (!copy)
            return -1;
        memcpy(copy, name, length);
        copy[length] = 0;
    }
    names = realloc(markNames, (markCount + 1) * sizeof(*markNames));
    if (!names) {
        free(copy);
        return -1;
    }
    markNames = names;
    markNames[markCount++] = copy;
    return eciInsertIndex(handle, (int)markCount) ? 0 : -1;
}

/* Decode one UTF-8 scalar. Malformed input yields U+FFFD and one byte. */
static uint32_t utf8_next(const unsigned char *at, size_t *length)
{
    if (at[0] < 0x80) {
        *length = 1;
        return at[0];
    }
    if ((at[0] & 0xe0) == 0xc0 && (at[1] & 0xc0) == 0x80 && at[0] >= 0xc2) {
        *length = 2;
        return ((uint32_t)(at[0] & 0x1f) << 6) | (at[1] & 0x3f);
    }
    if ((at[0] & 0xf0) == 0xe0 && (at[1] & 0xc0) == 0x80
        && (at[2] & 0xc0) == 0x80) {
        *length = 3;
        return ((uint32_t)(at[0] & 0x0f) << 12)
             | ((uint32_t)(at[1] & 0x3f) << 6) | (at[2] & 0x3f);
    }
    if ((at[0] & 0xf8) == 0xf0 && (at[1] & 0xc0) == 0x80
        && (at[2] & 0xc0) == 0x80 && (at[3] & 0xc0) == 0x80) {
        *length = 4;
        return ((uint32_t)(at[0] & 0x07) << 18)
             | ((uint32_t)(at[1] & 0x3f) << 12)
             | ((uint32_t)(at[2] & 0x3f) << 6) | (at[3] & 0x3f);
    }
    *length = 1;
    return 0xfffd;
}

static int utf8_encode(uint32_t codepoint, char *out)
{
    if (codepoint < 0x80) {
        out[0] = (char)codepoint;
        return 1;
    }
    if (codepoint < 0x800) {
        out[0] = (char)(0xc0 | (codepoint >> 6));
        out[1] = (char)(0x80 | (codepoint & 0x3f));
        return 2;
    }
    if (codepoint < 0x10000) {
        if (codepoint >= 0xd800 && codepoint <= 0xdfff)
            return 0;
        out[0] = (char)(0xe0 | (codepoint >> 12));
        out[1] = (char)(0x80 | ((codepoint >> 6) & 0x3f));
        out[2] = (char)(0x80 | (codepoint & 0x3f));
        return 3;
    }
    if (codepoint < 0x110000) {
        out[0] = (char)(0xf0 | (codepoint >> 18));
        out[1] = (char)(0x80 | ((codepoint >> 12) & 0x3f));
        out[2] = (char)(0x80 | ((codepoint >> 6) & 0x3f));
        out[3] = (char)(0x80 | (codepoint & 0x3f));
        return 4;
    }
    return 0;
}

/* Upper-case letters of the scripts the engine reads. */
static int is_upper(uint32_t c)
{
    if (c >= 'A' && c <= 'Z')
        return 1;
    if (c >= 0xc0 && c <= 0xde && c != 0xd7)
        return 1;
    /* Latin Extended-A alternates capital and small letters; the pairing
     * shifts by one after U+0138 and again after U+0148 and U+0178. */
    if ((c >= 0x100 && c <= 0x137) || (c >= 0x14a && c <= 0x177))
        return !(c & 1);
    if ((c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17e))
        return c & 1;
    if (c == 0x178)
        return 1;
    if ((c >= 0x391 && c <= 0x3a9) || (c >= 0x388 && c <= 0x38f) || c == 0x386)
        return 1;
    if (c >= 0x400 && c <= 0x42f)
        return 1;
    return 0;
}

static int is_letter_or_digit(uint32_t c)
{
    return c >= 0x80 || isalnum((int)c);
}

static int single_scalar(const char *text, uint32_t *scalar)
{
    size_t length;

    if (!*text)
        return 0;
    *scalar = utf8_next((const unsigned char *)text, &length);
    return text[length] == 0;
}

/* Punctuation mode "none". With server-side symbol preprocessing Speech
 * Dispatcher has already inserted the names it wants spoken and keeps some
 * punctuation for prosody; the engine would otherwise name many of those
 * retained symbols. Sentence punctuation, dashes, currency, apostrophes
 * inside words and brackets enclosing an aside stay. Only ASCII bytes are
 * judged; every byte of a multi-byte UTF-8 character is kept. */
static int word_byte(unsigned char value)
{
    return value >= 0x80 || isalnum(value);
}

static int opening_bracket(unsigned char value)
{
    return value == '(' || value == '[' || value == '{' || value == '<';
}

static int closing_bracket(unsigned char value)
{
    return value == ')' || value == ']' || value == '}' || value == '>';
}

static int bracket_kept(const unsigned char *text, const unsigned char *at)
{
    unsigned char value = *at;
    const unsigned char *scan;
    int depth = 0;

    if (opening_bracket(value)) {
        if (at[1] == 0 || at[1] == ' ' || (at > text && word_byte(at[-1])))
            return 0;
        if (value != '<')
            return 1;
        for (scan = at + 1; *scan; scan++) {
            if (*scan == '<')
                depth++;
            else if (*scan == '>' && depth-- == 0)
                return scan[-1] != ' ';
        }
        return 0;
    }
    if (at == text || at[-1] == ' ' || word_byte(at[1]))
        return 0;
    if (value != '>')
        return 1;
    for (scan = at; scan > text; scan--) {
        if (scan[-1] == '>')
            depth++;
        else if (scan[-1] == '<' && depth-- == 0)
            return scan[0] != ' ';
    }
    return 0;
}

/* The ECI tag that starts here, when the listener wants tags obeyed. */
static struct reloq_inline_tag voice_tag(const char *at)
{
    struct reloq_inline_tag none = { RELOQ_TAG_NONE, 0, 0 };

    if (*at != '`' || !options[OPTION_TAGS].value)
        return none;
    return reloq_inline_tag_read((const unsigned char *)at, strlen(at), 0);
}

static void suppress_spoken_punctuation(char *text)
{
    unsigned char *at;
    size_t tag;
    int changed;

    for (at = (unsigned char *)text; *at; at++) {
        unsigned char value = *at;

        if (value >= 0x80 || !ispunct(value))
            continue;
        if ((tag = voice_tag((const char *)at).length) > 0) {
            at += tag - 1;
            continue;
        }
        if (value == '\'' && at > (unsigned char *)text
            && word_byte(at[-1]) && word_byte(at[1]))
            continue;
        if (value == '-' || value == '$' || opening_bracket(value)
            || closing_bracket(value) || value == ',' || value == '.'
            || value == ';' || value == ':' || value == '?' || value == '!')
            continue;
        *at = ' ';
    }
    /* Brackets last, until nothing more goes: removing one can leave its
     * partner standing on its own. */
    do {
        changed = 0;
        for (at = (unsigned char *)text; *at; at++) {
            if ((tag = voice_tag((const char *)at).length) > 0) {
                at += tag - 1;
                continue;
            }
            if ((opening_bracket(*at) || closing_bracket(*at))
                && !bracket_kept((unsigned char *)text, at)) {
                *at = ' ';
                changed = 1;
            }
        }
    } while (changed);
}

static int add_text(ECIHand handle, const char *text, size_t length,
                    int characterMode)
{
    if (!length)
        return 0;
    queuedText = 1;
    return eciAddTextUtf8(handle, text, length, characterMode) ? 0 : -1;
}

/* Queue text, reporting the capital sound icon before each word that starts
 * with a capital when the client asked for icons. */
static int queue_text(ECIHand handle, char *text, int characterMode,
                      int suppressPunctuation)
{
    const unsigned char *at = (const unsigned char *)text;
    const char *segment = text;
    uint32_t previous = ' ';

    /* Also cover literal markup delivered as escaped text in protocol SSML. */
    if (options[OPTION_IGNORE_SSML].value && !characterMode && strchr(text, '<')) {
        size_t kept = reloq_filter_ssml((unsigned char *)text, strlen(text), NULL);
        text[kept] = 0;
    }
    if (suppressPunctuation)
        suppress_spoken_punctuation(text);
    /* A pause that a tag asks for is not needless silence. */
    if (!characterMode && options[OPTION_TAGS].value) {
        const char *tag;

        for (tag = strchr(text, '`'); tag; tag = strchr(tag + 1, '`'))
            if (voice_tag(tag).kind == RELOQ_TAG_PAUSE)
                skipSilence = 0;
    }
    if (spoken.capitals != SPD_CAP_ICON)
        return add_text(handle, text, strlen(text), characterMode);
    while (*at) {
        size_t length = characterMode ? 0 : voice_tag((const char *)at).length;
        uint32_t scalar;

        if (length) {
            previous = ' ';
            at += length;
            continue;
        }
        scalar = utf8_next(at, &length);

        if (is_upper(scalar) && (characterMode || !is_letter_or_digit(previous))) {
            if (add_text(handle, segment, (size_t)((const char *)at - segment),
                         characterMode) != 0
                || add_mark(handle, NULL, 0) != 0)
                return -1;
            segment = (const char *)at;
        }
        previous = scalar;
        at += length;
    }
    return add_text(handle, segment, strlen(segment), characterMode);
}

static int flush_text(ECIHand handle, TextBuffer *buffer, int characterMode,
                      int suppressPunctuation)
{
    int result;

    if (!buffer->length)
        return 0;
    result = queue_text(handle, buffer->data, characterMode, suppressPunctuation);
    buffer->length = 0;
    buffer->data[0] = 0;
    return result;
}

static int append_entity(TextBuffer *buffer, const char *entity, size_t length)
{
    static const struct { const char *name; const char *value; } entities[] = {
        { "amp", "&" }, { "lt", "<" }, { "gt", ">" },
        { "quot", "\"" }, { "apos", "'" }, { "nbsp", " " },
    };
    size_t i;

    if (length > 1 && entity[0] == '#') {
        char digits[16];
        char encoded[4];
        char *end;
        unsigned long value;
        int base = 10;
        size_t start = 1;
        int bytes;

        if (entity[1] == 'x' || entity[1] == 'X') {
            base = 16;
            start = 2;
        }
        if (length - start == 0 || length - start >= sizeof(digits))
            return buffer_append(buffer, " ", 1);
        memcpy(digits, entity + start, length - start);
        digits[length - start] = 0;
        value = strtoul(digits, &end, base);
        bytes = *end || value == 0 ? 0 : utf8_encode((uint32_t)value, encoded);
        return bytes ? buffer_append(buffer, encoded, (size_t)bytes)
                     : buffer_append(buffer, " ", 1);
    }
    for (i = 0; i < sizeof(entities) / sizeof(entities[0]); i++)
        if (strlen(entities[i].name) == length
            && !strncmp(entity, entities[i].name, length))
            return buffer_append(buffer, entities[i].value,
                                 strlen(entities[i].value));
    return buffer_append(buffer, " ", 1);
}

static const char *find_attribute(const char *tag, size_t length,
                                  const char *attribute, size_t *valueLength)
{
    const char *at = tag;
    const char *end = tag + length;
    size_t nameLength = strlen(attribute);

    while (at + nameLength < end) {
        if (at > tag && isspace((unsigned char)at[-1])
            && !strncasecmp(at, attribute, nameLength)
            && (at[nameLength] == '=' || isspace((unsigned char)at[nameLength]))) {
            const char *value = at + nameLength;
            const char *close;
            char quote;

            while (value < end && isspace((unsigned char)*value))
                value++;
            if (value >= end || *value != '=') {
                at++;
                continue;
            }
            value++;
            while (value < end && isspace((unsigned char)*value))
                value++;
            if (value >= end || (*value != '\'' && *value != '"')) {
                at++;
                continue;
            }
            quote = *value++;
            close = memchr(value, quote, (size_t)(end - value));
            if (!close)
                return NULL;
            *valueLength = (size_t)(close - value);
            return value;
        }
        at++;
    }
    return NULL;
}

static int tag_matches(const char *tag, size_t length, const char *name)
{
    size_t nameLength = strlen(name);
    char next;

    if (length < nameLength + 2 || tag[0] != '<' || tag[1] == '/')
        return 0;
    if (strncasecmp(tag + 1, name, nameLength))
        return 0;
    next = tag[nameLength + 1];
    return next == '>' || next == '/' || isspace((unsigned char)next);
}

static int contains_tag(const char *text, const char *name)
{
    const char *tag = text;

    while ((tag = strchr(tag, '<')) != NULL) {
        const char *end = strchr(tag, '>');

        if (!end)
            return 0;
        if (tag_matches(tag, (size_t)(end - tag + 1), name))
            return 1;
        tag = end + 1;
    }
    return 0;
}

static int queue_ssml(ECIHand handle, const char *data, int characterMode,
                      int suppressPunctuation)
{
    TextBuffer text = { 0 };
    const char *at = data;
    int result = 0;

    while (*at && result == 0) {
        if (*at == '<') {
            const char *end = strchr(at, '>');
            size_t length;

            if (!end) {
                result = buffer_append(&text, at, strlen(at));
                break;
            }
            length = (size_t)(end - at + 1);
            if (tag_matches(at, length, "mark")) {
                size_t nameLength;
                const char *name = find_attribute(at, length, "name",
                                                  &nameLength);

                if (name) {
                    result = flush_text(handle, &text, characterMode,
                                        suppressPunctuation);
                    if (result == 0)
                        result = add_mark(handle, name, nameLength);
                }
            } else if (tag_matches(at, length, "break")) {
                if (!characterMode)
                    result = buffer_append(&text, ", ", 2);
            } else if (!characterMode) {
                /* Other elements such as speak, s, p and voice keep words
                 * apart; their content is spoken. In character mode an
                 * added space would itself be named. */
                result = buffer_append(&text, " ", 1);
            }
            at = end + 1;
        } else if (*at == '&') {
            const char *end = strchr(at + 1, ';');

            if (end && end - at <= 12) {
                result = append_entity(&text, at + 1, (size_t)(end - at - 1));
                at = end + 1;
            } else {
                result = buffer_append(&text, at++, 1);
            }
        } else {
            size_t length = strcspn(at, "<&");

            result = buffer_append(&text, at, length);
            at += length;
        }
    }
    if (result == 0)
        result = flush_text(handle, &text, characterMode, suppressPunctuation);
    free(text.data);
    return result;
}

/* Key names such as "shift_a", "KP_Enter" or "control-alt-delete". */
static char *key_text(const char *data)
{
    TextBuffer text = { 0 };
    const char *at = data;

    if (!strncmp(at, "KP_", 3)) {
        if (buffer_append(&text, "keypad ", 7) != 0)
            goto failed;
        at += 3;
    }
    while (*at) {
        char value = *at == '_' || *at == '-' ? ' ' : *at;

        if (buffer_append(&text, &value, 1) != 0)
            goto failed;
        at++;
    }
    if (!text.data && buffer_append(&text, "", 0) != 0)
        goto failed;
    return text.data;

failed:
    free(text.data);
    return NULL;
}

static void free_voice_list(void)
{
    size_t i;

    if (!speechdVoices)
        return;
    for (i = 0; speechdVoices[i]; i++) {
        free(speechdVoices[i]->name);
        free(speechdVoices[i]->language);
        free(speechdVoices[i]->variant);
        free(speechdVoices[i]);
    }
    free(speechdVoices);
    speechdVoices = NULL;
}

static int allocate_voice_list(void)
{
    size_t at = 0;
    size_t language, preset;

    speechdVoices = calloc(LANGUAGE_COUNT * PRESET_COUNT + 1,
                           sizeof(*speechdVoices));
    if (!speechdVoices)
        return -1;
    for (language = 0; language < LANGUAGE_COUNT; language++) {
        if (!available[language])
            continue;
        for (preset = 0; preset < PRESET_COUNT; preset++) {
            size_t length = strlen(presets[preset].name)
                          + strlen(languages[language].name) + 4;
            SPDVoice *voice = calloc(1, sizeof(*voice));

            if (!voice)
                return -1;
            speechdVoices[at++] = voice;
            voice->name = malloc(length);
            voice->language = copy_string(languages[language].locale);
            voice->variant = copy_string("none");
            if (!voice->name || !voice->language || !voice->variant)
                return -1;
            snprintf(voice->name, length, "%s (%s)", presets[preset].name,
                     languages[language].name);
        }
    }
    return 0;
}

static int queue_message(ECIHand handle, const char *data,
                         SPDMessageType messageType)
{
    char *prepared = NULL;
    const char *message = data;
    int characterMode = 0;
    int suppressPunctuation;
    int result;
    uint32_t scalar;

    switch (messageType) {
    case SPD_MSGTYPE_SOUND_ICON:
        /* The server plays the icon; nothing is spoken. */
        pendingIcon = copy_string(data);
        return pendingIcon ? 0 : -1;
    case SPD_MSGTYPE_KEY:
        if (single_scalar(data, &scalar)) {
            characterMode = 1;
        } else {
            prepared = key_text(data);
            if (!prepared)
                return -1;
            message = prepared;
        }
        break;
    case SPD_MSGTYPE_CHAR:
    case SPD_MSGTYPE_SPELL:
        characterMode = 1;
        break;
    case SPD_MSGTYPE_TEXT:
    default:
        if (spoken.spelling == SPD_SPELL_ON)
            characterMode = 1;
        break;
    }
    suppressPunctuation = !characterMode && messageType == SPD_MSGTYPE_TEXT
                       && spoken.punctuation == SPD_PUNCT_NONE;
    if (contains_tag(message, "speak") || contains_tag(message, "mark")
        || contains_tag(message, "break")) {
        result = queue_ssml(handle, message, characterMode, suppressPunctuation);
    } else {
        /* queue_text may rewrite punctuation in place. */
        size_t length = strlen(message) + 1;
        char *copy = malloc(length);

        if (copy) {
            memcpy(copy, message, length);
            result = queue_text(handle, copy, characterMode, suppressPunctuation);
        } else {
            result = -1;
        }
        free(copy);
    }
    free(prepared);
    return result;
}

static int capital_character(const char *data, SPDMessageType messageType)
{
    uint32_t scalar;

    return (messageType == SPD_MSGTYPE_CHAR || messageType == SPD_MSGTYPE_KEY)
        && single_scalar(data, &scalar) && is_upper(scalar);
}

static void free_settings(ModuleSettings *old)
{
    free(old->language);
    old->language = NULL;
    free(old->synthesisVoice);
    old->synthesisVoice = NULL;
}

static void check_community_dictionaries(void)
{
    if (options[OPTION_COMMUNITY].value && !dictionary_folder())
        warn("%s", "the community dictionaries are not installed; "
             "speaking without them");
}

/* Speak one message, from its BEGIN to its END, STOP or PAUSE. */
static void speak(const Message *message)
{
    ECIHand handle;
    int synthesized = 1;
    size_t language;

    free_settings(&spoken);
    spoken = message->settings;
    pauseIndexReached = 0;
    queuedText = 0;
    soundSent = 0;
    skipSilence = 1;
    clear_marks();
    free(pendingIcon);
    pendingIcon = NULL;
    if (read_settings()) {
        debug_log("read the settings%s", "");
        check_community_dictionaries();
        for (language = 0; language < LANGUAGE_COUNT; language++)
            engines[language].warm = 0;
    }
    handle = configure_engine(capital_character(message->text, message->type));
    if (!handle || queue_message(handle, message->text, message->type) != 0) {
        if (handle)
            eciClearInput(handle);
        warn("%s", "a message could not be spoken");
        module_report_event_begin();
        module_report_event_stop();
        return;
    }
    module_report_event_begin();
    if (pendingIcon)
        module_report_icon(pendingIcon);
    if (queuedText) {
        pthread_mutex_lock(&stateMutex);
        activeEngine = handle;
        pthread_mutex_unlock(&stateMutex);
        if (!atomic_load(&stopRequested))
            synthesized = eciSynthesize(handle) > 0;
        if (!eciSynchronize(handle))
            synthesized = 0;
        pthread_mutex_lock(&stateMutex);
        activeEngine = NULL;
        pthread_mutex_unlock(&stateMutex);
        if (!synthesized || atomic_load(&stopRequested) || pauseIndexReached)
            eciClearInput(handle);
    }
    /* A pause takes effect at Speech Dispatcher's next own mark, from where
     * the server resumes. A message that ended first simply ended. */
    if (pauseIndexReached)
        module_report_event_pause();
    else if (atomic_load(&stopRequested) || !synthesized)
        module_report_event_stop();
    else
        module_report_event_end();
}

/* The speaker thread: messages first, and preparing the languages that were
 * not used yet when there is nothing to say for a moment. */
static void *speaker_main(void *unused)
{
    int ready = prepare_engine(currentLanguage) != NULL;

    (void)unused;
    check_community_dictionaries();
    if (ready)
        warm_engine(currentLanguage);
    pthread_mutex_lock(&stateMutex);
    speakerStarted = ready ? 1 : -1;
    pthread_cond_broadcast(&stateChanged);
    while (ready && !closing) {
        if (waiting.text) {
            Message message = waiting;

            memset(&waiting, 0, sizeof(waiting));
            speaking = 1;
            atomic_store(&messageWaiting, 0);
            pthread_mutex_unlock(&stateMutex);
            speak(&message);
            free(message.text);
            pthread_mutex_lock(&stateMutex);
            speaking = 0;
            pthread_cond_broadcast(&stateChanged);
        } else {
            size_t language = cold_language();
            struct timespec until;

            if (language >= LANGUAGE_COUNT) {
                pthread_cond_wait(&stateChanged, &stateMutex);
                continue;
            }
            clock_gettime(CLOCK_MONOTONIC, &until);
            until.tv_nsec += 100000000;
            if (until.tv_nsec >= 1000000000) {
                until.tv_nsec -= 1000000000;
                until.tv_sec++;
            }
            if (pthread_cond_timedwait(&stateChanged, &stateMutex, &until)
                    == ETIMEDOUT && !waiting.text && !closing) {
                pthread_mutex_unlock(&stateMutex);
                warm_engine(language);
                pthread_mutex_lock(&stateMutex);
            }
        }
    }
    pthread_mutex_unlock(&stateMutex);
    return NULL;
}

static void wait_until_silent(void)
{
    pthread_mutex_lock(&stateMutex);
    while (waiting.text || speaking)
        pthread_cond_wait(&stateChanged, &stateMutex);
    pthread_mutex_unlock(&stateMutex);
}

/* ---------------------------------------------------------------------- */
/* Module interface                                                        */

int module_config(const char *configFile)
{
    if (configFile && *configFile)
        moduleConfiguration = strdup(configFile);
    read_settings();
    return 0;
}

int module_init(char **statusInfo)
{
    unsigned int ids[64];
    int count = (int)(sizeof(ids) / sizeof(ids[0]));
    char version[64] = { 0 };
    char status[128];
    pthread_condattr_t monotonic;
    pthread_attr_t attributes;
    size_t i;
    int j, started;

    module_audio_set_server();
    if (eciGetAvailableLanguages(ids, &count) != 0 || count < 1) {
        *statusInfo = copy_string("ReLoq C reports no languages");
        return -1;
    }
    for (j = 0; j < count; j++)
        for (i = 0; i < LANGUAGE_COUNT; i++)
            if ((unsigned int)languages[i].id == ids[j])
                available[i] = 1;
    i = language_for("en-US");
    if (i >= LANGUAGE_COUNT)
        i = default_language();
    if (allocate_voice_list() != 0 || i >= LANGUAGE_COUNT) {
        *statusInfo = copy_string("ReLoq C could not start its engine");
        return -1;
    }
    currentLanguage = i;
    pthread_condattr_init(&monotonic);
    pthread_condattr_setclock(&monotonic, CLOCK_MONOTONIC);
    pthread_cond_init(&stateChanged, &monotonic);
    pthread_condattr_destroy(&monotonic);
    /* As much stack as a main thread usually has. */
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, 8 * 1024 * 1024);
    speakerRunning = pthread_create(&speaker, &attributes, speaker_main, NULL) == 0;
    pthread_attr_destroy(&attributes);
    pthread_mutex_lock(&stateMutex);
    while (speakerRunning && !speakerStarted)
        pthread_cond_wait(&stateChanged, &stateMutex);
    started = speakerStarted;
    pthread_mutex_unlock(&stateMutex);
    if (started != 1) {
        *statusInfo = copy_string("ReLoq C could not start its engine");
        return -1;
    }
    eciVersion(version);
    version[sizeof(version) - 1] = 0;
    snprintf(status, sizeof(status), "ReLoq C %s initialized", version);
    *statusInfo = copy_string(status);
    debug_log("%s", status);
    return 0;
}

SPDVoice **module_list_voices(void)
{
    return speechdVoices;
}

/* The helper holds module_stdout_mutex and confirms the message when this
 * returns, so that its confirmation comes before the speaker's BEGIN. */
int module_speak(char *data, size_t bytes, SPDMessageType messageType)
{
    Message message = { NULL, messageType, settings };

    if (!speakerRunning || bytes == SIZE_MAX || !(message.text = malloc(bytes + 1)))
        return 0;
    memcpy(message.text, data, bytes);
    message.text[bytes] = 0;
    message.settings.language = copy_string(settings.language);
    message.settings.synthesisVoice = copy_string(settings.synthesisVoice);
    /* The server waits for the end of a message before it sends the next. A
     * client that does not must wait here, while the speaker can write. */
    pthread_mutex_unlock(&module_stdout_mutex);
    wait_until_silent();
    pthread_mutex_lock(&module_stdout_mutex);
    pthread_mutex_lock(&stateMutex);
    atomic_store(&stopRequested, 0);
    atomic_store(&pauseRequested, 0);
    waiting = message;
    atomic_store(&messageWaiting, 1);
    pthread_cond_broadcast(&stateChanged);
    pthread_mutex_unlock(&stateMutex);
    return 1;
}

int module_stop(void)
{
    pthread_mutex_lock(&stateMutex);
    if (waiting.text || speaking) {
        atomic_store(&stopRequested, 1);
        if (activeEngine)
            eciStop(activeEngine);
    }
    pthread_mutex_unlock(&stateMutex);
    return 0;
}

size_t module_pause(void)
{
    pthread_mutex_lock(&stateMutex);
    if (waiting.text || speaking)
        atomic_store(&pauseRequested, 1);
    pthread_mutex_unlock(&stateMutex);
    return 0;
}

int module_close(void)
{
    size_t i;

    if (speakerRunning) {
        module_stop();
        pthread_mutex_lock(&stateMutex);
        closing = 1;
        atomic_store(&messageWaiting, 1);
        pthread_cond_broadcast(&stateChanged);
        pthread_mutex_unlock(&stateMutex);
        pthread_join(speaker, NULL);
        speakerRunning = 0;
        pthread_cond_destroy(&stateChanged);
    }
    for (i = 0; i < LANGUAGE_COUNT; i++) {
        if (engines[i].handle)
            eciDelete(engines[i].handle);
        free(engines[i].dictionaries);
        memset(&engines[i], 0, sizeof(engines[i]));
    }
    clear_marks();
    free(pendingIcon);
    pendingIcon = NULL;
    free_voice_list();
    free(waiting.text);
    free_settings(&waiting.settings);
    memset(&waiting, 0, sizeof(waiting));
    free_settings(&spoken);
    free_settings(&settings);
    free(dictionaryDirectory);
    dictionaryDirectory = NULL;
    pthread_mutex_lock(&logMutex);
    if (debugFile) {
        fclose(debugFile);
        debugFile = NULL;
    }
    pthread_mutex_unlock(&logMutex);
    return 0;
}

static int set_string(char **target, const char *value)
{
    char *copy = copy_string(value);

    if (strcmp(value, "NULL") && !copy)
        return -1;
    free(*target);
    *target = copy;
    return 0;
}

int module_set(const char *variable, const char *value)
{
    int parsed;

    if (!strcmp(variable, "rate"))
        return parse_number(value, -100, 100, &settings.rate);
    if (!strcmp(variable, "pitch"))
        return parse_number(value, -100, 100, &settings.pitch);
    if (!strcmp(variable, "pitch_range"))
        return parse_number(value, -100, 100, &settings.pitchRange);
    if (!strcmp(variable, "volume"))
        return parse_number(value, -100, 100, &settings.volume);
    if (!strcmp(variable, "punctuation_mode")) {
        if (!strcmp(value, "all")) settings.punctuation = SPD_PUNCT_ALL;
        else if (!strcmp(value, "none")) settings.punctuation = SPD_PUNCT_NONE;
        else if (!strcmp(value, "some")) settings.punctuation = SPD_PUNCT_SOME;
        else if (!strcmp(value, "most")) settings.punctuation = SPD_PUNCT_MOST;
        else return -1;
        return 0;
    }
    if (!strcmp(variable, "spelling_mode")) {
        if (!strcmp(value, "on")) settings.spelling = SPD_SPELL_ON;
        else if (!strcmp(value, "off")) settings.spelling = SPD_SPELL_OFF;
        else return -1;
        return 0;
    }
    if (!strcmp(variable, "cap_let_recogn")) {
        if (!strcmp(value, "none")) settings.capitals = SPD_CAP_NONE;
        else if (!strcmp(value, "spell")) settings.capitals = SPD_CAP_SPELL;
        else if (!strcmp(value, "icon")) settings.capitals = SPD_CAP_ICON;
        else return -1;
        return 0;
    }
    if (!strcmp(variable, "voice")) {
        static const char *const names[] = {
            "male1", "male2", "male3", "female1", "female2", "female3",
            "child_male", "child_female"
        };

        for (parsed = 0; parsed < 8; parsed++)
            if (!strcmp(value, names[parsed])) {
                settings.voiceType = (SPDVoiceType)(parsed + 1);
                return 0;
            }
        return -1;
    }
    if (!strcmp(variable, "language"))
        return set_string(&settings.language, value);
    if (!strcmp(variable, "synthesis_voice"))
        return set_string(&settings.synthesisVoice, value);
    return -1;
}

int module_audio_set(const char *variable, const char *value)
{
    return !strcmp(variable, "audio_output_method")
        && !strcmp(value, "server") ? 0 : -1;
}

int module_audio_init(char **statusInfo)
{
    (void)statusInfo;
    return 0;
}

int module_loglevel_set(const char *variable, const char *value)
{
    if (strcmp(variable, "log_level"))
        return -1;
    return parse_number(value, 0, 5, &logLevel);
}

int module_debug(int enable, const char *filename)
{
    FILE *file = NULL;

    if (enable) {
        if (!filename)
            return -1;
        file = fopen(filename, "w");
        if (!file)
            return -1;
    }
    pthread_mutex_lock(&logMutex);
    if (debugFile)
        fclose(debugFile);
    debugFile = file;
    debugEnabled = enable;
    pthread_mutex_unlock(&logMutex);
    return 0;
}

int module_loop(void)
{
    int result = module_process(STDIN_FILENO, 1);

    /* Commands that came from a file or a pipe are still being spoken. */
    if (result != 0)
        wait_until_silent();
    return result;
}

/* ---------------------------------------------------------------------- */
/* The settings command, after the one of the other voices for Speech
 * Dispatcher (sd_engine.c, MIT). Its answers are plain sentences, one a
 * line, for people who hear them.                                         */

static void append_text(TextBuffer *buffer, const char *text)
{
    buffer_append(buffer, text, strlen(text));
}

/* One line about one setting. */
static void tell(const Option *option)
{
    TextBuffer line = { 0 };
    char *part;

    append_text(&line, option->name);
    append_text(&line, " is ");
    if (option->file) {
        append_text(&line, dictionaryDirectory ? dictionaryDirectory : "not set");
        append_text(&line, ". It is ");
        append_text(&line, option->about);
        append_text(&line, ".");
    } else if (option->words) {
        append_text(&line, option->words[option->value - option->minimum]);
        append_text(&line, ". It is ");
        append_text(&line, option->about);
        append_text(&line, ": ");
        append_words(&line, option);
        append_text(&line, "; ");
        append_text(&line, option->words[option->initial - option->minimum]);
        append_text(&line, " at first.");
    } else {
        part = option->value == OWN_VALUE ? strdup("each voice's own")
                                          : format_string("%d", option->value);
        append_text(&line, part ? part : "");
        free(part);
        append_text(&line, ". It is ");
        append_text(&line, option->about);
        part = option->initial == OWN_VALUE
             ? format_string(": %d to %d, or default for each voice's own.",
                             option->minimum, option->maximum)
             : format_string(": %d to %d; %d at first.",
                             option->minimum, option->maximum, option->initial);
        append_text(&line, part ? part : "");
        free(part);
    }
    puts(line.data ? line.data : option->name);
    free(line.data);
}

/* Say so when a setting is not heard because of another one. */
static void tell_dependence(const Option *option)
{
    int index = (int)(option - options);
    int rate = sampleRates[options[OPTION_SAMPLE_RATE].value].hertz;
    int filter = index >= OPTION_FILTERS && index < OPTION_TIMING
        ? (index - OPTION_FILTERS) / RELOQ_ECI_EQ_FILTER_STRIDE : -1;
    int band = index >= OPTION_EQUALIZER_BANDS && index < OPTION_FILTERS;

    if ((filter >= 0 || band || index == OPTION_EQUALIZER_PRESET)
        && !options[OPTION_EQUALIZER].value)
        puts("The equalizer is off. It is heard when Equalizer is yes.");
    if (band && options[OPTION_EQUALIZER_PRESET].value != CUSTOM_EQUALIZER)
        puts("It is heard when EqualizerPreset is custom.");
    if (index == OPTION_EQUALIZER && option->value)
        puts("It changes the sound as EqualizerPreset and the filters say.");
    if (filter >= 0) {
        const Option *first = &options[OPTION_FILTERS
                                       + filter * RELOQ_ECI_EQ_FILTER_STRIDE];

        if (!first[0].value)
            printf("It is heard when %s is yes.\n", first[0].name);
        if (!first[2].value)
            printf("It is heard when %s is not 0.\n", first[2].name);
        if (first[1].value >= rate / 2)
            printf("With SampleRate %d it is heard when %s is below %d.\n",
                   rate, first[1].name, rate / 2);
    }
    if (index == OPTION_MELLOW && option->value && rate < 16000)
        printf("SampleRate is %d now. It is heard from 16000 on.\n", rate);
    if (index == OPTION_PITCH_HERTZ && option->value > rate / 2)
        printf("With SampleRate %d the highest pitch is %d.\n", rate, rate / 2);
    if (index == OPTION_RATE_BOOST && options[OPTION_RATE_WPM].value)
        puts("RateWPM is set, so the screen reader's rate is not used.");
    if (index == OPTION_CAMEL_PRIORITY && !options[OPTION_CAMEL].value)
        puts("It is heard when CamelCase is yes.");
    if (index == OPTION_TAGS && option->value)
        puts("Speech Dispatcher takes the ` sign out of texts before the voice "
             "gets them, unless speechd.conf has the line: SymbolsPreproc \"none\"");
    if (index == OPTION_COMMUNITY && option->value && dictionaryDirectory)
        puts("DictionaryDirectory is set, so that folder is used instead.");
}

/* Change one line of a settings file, or take it out when value is NULL.
 * Without a name, take all settings out. */
static int change_file(const char *path, const char *name, const char *value)
{
    char *contents = read_file(path);
    char *folder = strdup(path);
    char *temporary = format_string("%s.new", path);
    char *at, *line, *next, *itsName, *itsValue;
    FILE *file = NULL;
    int result = 1;

    if (folder && temporary) {
        for (at = strchr(folder + 1, '/'); at; at = strchr(at + 1, '/')) {
            *at = 0;
            mkdir(folder, 0755);
            *at = '/';
        }
        file = fopen(temporary, "w");
    }
    if (file) {
        if (!contents)
            fputs("# Settings of the ReLoq C voice. reloq-settings lists them all.\n",
                  file);
        for (line = contents; line && *line; line = next) {
            char *copy;

            next = line + strcspn(line, "\n");
            if (*next)
                *next++ = 0;
            copy = strdup(line);
            if (!copy || !split_line(copy, &itsName, &itsValue)
                || (name && strcasecmp(itsName, name)))
                fprintf(file, "%s\n", line);
            free(copy);
        }
        if (name && value)
            fprintf(file, "%s %s\n", name, value);
        result = fclose(file) != 0 || rename(temporary, path) != 0;
    }
    if (result)
        fprintf(stderr, "%s could not be written: %s\n", path, strerror(errno));
    free(contents);
    free(folder);
    free(temporary);
    return result;
}

/* For programs: name, kind, minimum, maximum, default and words. */
static int list_options(void)
{
    size_t i;
    int j;

    for (i = 0; i < OPTION_COUNT; i++) {
        const Option *option = &options[i];

        printf("%s\t%s\t%d\t%d\t", option->name,
               option->file ? "file" : option->words ? "words" : "number",
               option->minimum, option->maximum);
        if (option->initial == OWN_VALUE)
            fputs("own\t", stdout);
        else
            printf("%d\t", option->initial);
        for (j = 0; option->words && j <= option->maximum - option->minimum; j++)
            printf("%s%s", j ? "," : "", option->words[j]);
        putchar('\n');
    }
    return 0;
}

/* Speech Dispatcher names the module's configuration when it starts the
 * module. For the command, it is where Speech Dispatcher looks for it. */
static void find_module_configuration(void)
{
    static const char rest[] = "/speech-dispatcher/modules/reloq.conf";
    char *path = personal_path("XDG_CONFIG_HOME", "/.config", rest);

    if (path && access(path, R_OK) != 0) {
        free(path);
        path = format_string("/etc%s", rest);
    }
    moduleConfiguration = path;
}

/* The whole path of a folder of dictionaries, or NULL after saying why not. */
static char *check_folder(const char *name, const char *value)
{
    char *path = realpath(value, NULL);

    if (!path) {
        fprintf(stderr, "%s can be a folder that is there, or default for none. "
                "%s: %s.\n", name, value, strerror(errno));
        return NULL;
    }
    if (!holds_dictionaries(path)) {
        fprintf(stderr, "%s can be a folder with pronunciation dictionaries, or "
                "default for none. Their names are like ENUmain.dic, ENURoot.dic "
                "and ENUabbr.dic. There are none in %s.\n", name, path);
        free(path);
        return NULL;
    }
    return path;
}

static int settings_command(int count, char **arguments)
{
    static const char help[] =
        "reloq-settings                    lists the settings and what they are now\n"
        "reloq-settings SETTING            tells about one\n"
        "reloq-settings SETTING VALUE      changes it; it is heard from the next message on\n"
        "reloq-settings SETTING default    puts it back\n"
        "reloq-settings --reset            puts all of them back\n"
        "With --system as the first word, for everybody on this computer (it needs sudo).\n";
    TextBuffer words = { 0 };
    const char *path;
    char *value, *problem;
    Option *option;
    int file = FILE_PERSONAL, number = 0, removed, result, i;

    if (count > 0 && !strcmp(arguments[0], "--system")) {
        file = FILE_EVERYBODY;
        count--;
        arguments++;
    }
    path = settings_path(file);
    if (count > 0 && (!strcmp(arguments[0], "--help") || !strcmp(arguments[0], "-h"))) {
        fputs(help, stdout);
        return 0;
    }
    if (!path) {
        fputs("There is not enough memory.\n", stderr);
        return 1;
    }
    if (count > 0 && !strcmp(arguments[0], "--reset")) {
        if (change_file(path, NULL, NULL) != 0)
            return 1;
        puts("Every setting is back to what it was at first.");
        return 0;
    }
    find_module_configuration();
    read_settings();
    if (count == 0) {
        for (i = 0; i < OPTION_COUNT; i++)
            tell(&options[i]);
        return 0;
    }
    option = find_option(arguments[0]);
    if (!option) {
        fprintf(stderr, "There is no setting called %s. reloq-settings lists them.\n",
                arguments[0]);
        return 2;
    }
    if (count == 1) {
        tell(option);
        tell_dependence(option);
        return 0;
    }
    for (i = 1; i < count; i++) {
        if (i > 1)
            append_text(&words, " ");
        append_text(&words, arguments[i]);
    }
    if (!words.data)
        return 1;
    removed = !strcasecmp(words.data, "default")
           || (option->file && !strcasecmp(words.data, "none"));
    value = words.data;
    if (option->file && !removed) {
        value = check_folder(option->name, words.data);
        free(words.data);
        if (!value)
            return 2;
    } else if (!option->file) {
        problem = parse_option(option, value, &number);
        if (problem) {
            fprintf(stderr, "%s.\n", problem);
            free(problem);
            free(value);
            return 2;
        }
    }
    if (option == &options[OPTION_COMMUNITY] && number && !community_folder()) {
        fputs("The community's dictionaries are not installed with this voice, so "
              "CommunityDictionaries stays no.\n", stderr);
        free(value);
        return 2;
    }
    result = change_file(path, option->name, removed ? NULL : value);
    free(value);
    if (result != 0)
        return 1;
    read_settings();
    tell(option);
    if (!option->file && !removed && option->value != number)
        puts("Your own settings say something else, and they come before those "
             "for everybody.");
    tell_dependence(option);
    return 0;
}

/* The main function of the Speech Dispatcher helper, renamed by the build. */
int speechd_module_main(int argc, char *argv[]);

int main(int argc, char *argv[])
{
    if (argc > 1 && !strcmp(argv[1], "--settings"))
        return settings_command(argc - 2, argv + 2);
    if (argc > 1 && !strcmp(argv[1], "--options"))
        return list_options();
    if (argc > 1 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) {
        puts("sd_reloq is the ReLoq C voice for Speech Dispatcher, which starts it.\n"
             "sd_reloq --settings    lists the settings; --settings --help tells more\n"
             "sd_reloq --options     lists the settings for programs");
        return 0;
    }
    return speechd_module_main(argc, argv);
}
