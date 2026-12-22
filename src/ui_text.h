#ifndef UI_TEXT_H
#define UI_TEXT_H

/* The PS5 notifications, in the console's language: English, Portuguese, Spanish, French, German, Russian or
 * Japanese, else English. */

typedef enum {
    UI_RUNNING,      /* %s version */
    UI_RUNNING_IP,   /* %s version, %s IP, %d port */
    UI_DL_STARTED,   /* %s file name */
    UI_DL_DONE,      /* %s file name */
    UI_DL_FAILED,    /* %s file name */
    UI_EXTRACT_DONE, /* %s file name */
    UI_EXTRACT_FAILED,  /* %s file name */
    UI_PKG_DONE,     /* %s game or file name */
    UI_PKG_FAILED,   /* %s game or file name */
    UI_CATCH_ADDED,  /* %s file name */
    UI_TOR_DONE,     /* %s torrent name */
    UI_TOR_FAILED,   /* %s torrent name */
    UI_UPDATING,     /* %s version */
    UI_UPDATE_MANUAL,   /* %s version */
    UI_STOPPED,
    UI_CRASH,        /* %d signal */
    UI_COUNT
} ui_msg_t;

/* The text of msg in the console's language. */
const char *ui_text(ui_msg_t msg);

/* "en", "pt", "es", "fr", "de", "ru" or "ja", for the page. */
const char *ui_lang_code(void);

#endif /* UI_TEXT_H */
