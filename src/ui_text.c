#include "ui_text.h"

#ifdef __PROSPERO__
int sceSystemServiceParamGetInt(int param_id, int *value);
#define SYSTEM_PARAM_LANG 1
#endif

enum { LANG_EN, LANG_PT, LANG_ES, LANG_FR, LANG_DE, LANG_RU, LANG_JA, LANG_COUNT };

/* The same languages as OmniPad */
static const char *const k_codes[LANG_COUNT] = { "en", "pt", "es", "fr", "de", "ru", "ja" };

static const char *const k_text[LANG_COUNT][UI_COUNT] = {
    [LANG_EN] = {
        [UI_RUNNING] = "PS5 Download Manager %s running. Open it in the Media tab",
        [UI_RUNNING_IP] = "PS5 Download Manager %s running. Media tab, or http://%s:%d on your phone or PC",
        [UI_DL_STARTED] = "Downloading %s",
        [UI_DL_DONE] = "Download finished: %s",
        [UI_DL_FAILED] = "Download failed: %s. See why on the page",
        [UI_EXTRACT_DONE] = "Extraction finished: %s",
        [UI_EXTRACT_FAILED] = "Extraction failed: %s. See why on the page",
        [UI_PKG_DONE] = "Installed: %s",
        [UI_PKG_FAILED] = "Installation failed: %s. See why on the page",
        [UI_CATCH_ADDED] = "Link found: %s. It is in the downloads",
        [UI_TOR_DONE] = "Torrent finished: %s",
        [UI_TOR_FAILED] = "Torrent failed: %s. See why on the page",
        [UI_UPDATING] = "Updating PS5 Download Manager to %s",
        [UI_UPDATE_MANUAL] = "PS5 Download Manager %s is downloaded. Send /data/ps5dm/update/PS5-Download-Manager.elf with your loader",
        [UI_STOPPED] = "PS5 Download Manager stopped",
        [UI_CRASH] = "PS5 Download Manager stopped by an error (signal %d). Log: /data/ps5dm/ps5dm.txt",
    },
    [LANG_PT] = {
        [UI_RUNNING] = "PS5 Download Manager %s ativo. Abra pela aba Mídia",
        [UI_RUNNING_IP] = "PS5 Download Manager %s ativo. Aba Mídia, ou http://%s:%d no celular ou PC",
        [UI_DL_STARTED] = "Baixando %s",
        [UI_DL_DONE] = "Download concluído: %s",
        [UI_DL_FAILED] = "Download falhou: %s. Veja o motivo na página",
        [UI_EXTRACT_DONE] = "Extração concluída: %s",
        [UI_EXTRACT_FAILED] = "Extração falhou: %s. Veja o motivo na página",
        [UI_PKG_DONE] = "Instalado: %s",
        [UI_PKG_FAILED] = "Instalação falhou: %s. Veja o motivo na página",
        [UI_CATCH_ADDED] = "Link encontrado: %s. Já está nos downloads",
        [UI_TOR_DONE] = "Torrent concluído: %s",
        [UI_TOR_FAILED] = "O torrent falhou: %s. Veja o motivo na página",
        [UI_UPDATING] = "Atualizando o PS5 Download Manager para %s",
        [UI_UPDATE_MANUAL] = "PS5 Download Manager %s baixado. Envie /data/ps5dm/update/PS5-Download-Manager.elf pelo seu loader",
        [UI_STOPPED] = "PS5 Download Manager parou",
        [UI_CRASH] = "PS5 Download Manager parou por um erro (sinal %d). Log: /data/ps5dm/ps5dm.txt",
    },
    [LANG_ES] = {
        [UI_RUNNING] = "PS5 Download Manager %s activo. Ábrelo en la pestaña Multimedia",
        [UI_RUNNING_IP] = "PS5 Download Manager %s activo. Pestaña Multimedia, o http://%s:%d en el móvil o PC",
        [UI_DL_STARTED] = "Descargando %s",
        [UI_DL_DONE] = "Descarga terminada: %s",
        [UI_DL_FAILED] = "La descarga falló: %s. Mira el motivo en la página",
        [UI_EXTRACT_DONE] = "Extracción terminada: %s",
        [UI_EXTRACT_FAILED] = "La extracción falló: %s. Mira el motivo en la página",
        [UI_PKG_DONE] = "Instalado: %s",
        [UI_PKG_FAILED] = "La instalación falló: %s. Mira el motivo en la página",
        [UI_CATCH_ADDED] = "Enlace encontrado: %s. Ya está en las descargas",
        [UI_TOR_DONE] = "Torrent terminado: %s",
        [UI_TOR_FAILED] = "El torrent falló: %s. Mira el motivo en la página",
        [UI_UPDATING] = "Actualizando PS5 Download Manager a %s",
        [UI_UPDATE_MANUAL] = "PS5 Download Manager %s descargado. Envía /data/ps5dm/update/PS5-Download-Manager.elf con tu loader",
        [UI_STOPPED] = "PS5 Download Manager se detuvo",
        [UI_CRASH] = "PS5 Download Manager se detuvo por un error (señal %d). Log: /data/ps5dm/ps5dm.txt",
    },
    [LANG_FR] = {
        [UI_RUNNING] = "PS5 Download Manager %s actif. Ouvrez-le dans l'onglet Multimédia",
        [UI_RUNNING_IP] = "PS5 Download Manager %s actif. Onglet Multimédia, ou http://%s:%d sur le téléphone ou le PC",
        [UI_DL_STARTED] = "Téléchargement de %s",
        [UI_DL_DONE] = "Téléchargement terminé : %s",
        [UI_DL_FAILED] = "Échec du téléchargement : %s. Voir la raison sur la page",
        [UI_EXTRACT_DONE] = "Extraction terminée : %s",
        [UI_EXTRACT_FAILED] = "Échec de l'extraction : %s. Voir la raison sur la page",
        [UI_PKG_DONE] = "Installé : %s",
        [UI_PKG_FAILED] = "Échec de l'installation : %s. Voir la raison sur la page",
        [UI_CATCH_ADDED] = "Lien trouvé : %s. Il est dans les téléchargements",
        [UI_TOR_DONE] = "Torrent terminé : %s",
        [UI_TOR_FAILED] = "Le torrent a échoué : %s. Voyez pourquoi sur la page",
        [UI_UPDATING] = "Mise à jour de PS5 Download Manager vers %s",
        [UI_UPDATE_MANUAL] = "PS5 Download Manager %s est téléchargé. Envoyez /data/ps5dm/update/PS5-Download-Manager.elf avec votre loader",
        [UI_STOPPED] = "PS5 Download Manager s'est arrêté",
        [UI_CRASH] = "PS5 Download Manager s'est arrêté sur une erreur (signal %d). Log : /data/ps5dm/ps5dm.txt",
    },
    [LANG_DE] = {
        [UI_RUNNING] = "PS5 Download Manager %s läuft. Öffne ihn im Medien-Tab",
        [UI_RUNNING_IP] = "PS5 Download Manager %s läuft. Medien-Tab oder http://%s:%d am Handy oder PC",
        [UI_DL_STARTED] = "Lade %s herunter",
        [UI_DL_DONE] = "Download fertig: %s",
        [UI_DL_FAILED] = "Download fehlgeschlagen: %s. Den Grund zeigt die Seite",
        [UI_EXTRACT_DONE] = "Entpacken fertig: %s",
        [UI_EXTRACT_FAILED] = "Entpacken fehlgeschlagen: %s. Den Grund zeigt die Seite",
        [UI_PKG_DONE] = "Installiert: %s",
        [UI_PKG_FAILED] = "Installation fehlgeschlagen: %s. Den Grund zeigt die Seite",
        [UI_CATCH_ADDED] = "Link gefunden: %s. Er ist bei den Downloads",
        [UI_TOR_DONE] = "Torrent fertig: %s",
        [UI_TOR_FAILED] = "Torrent fehlgeschlagen: %s. Den Grund zeigt die Seite",
        [UI_UPDATING] = "PS5 Download Manager wird auf %s aktualisiert",
        [UI_UPDATE_MANUAL] = "PS5 Download Manager %s ist heruntergeladen. Sende /data/ps5dm/update/PS5-Download-Manager.elf mit deinem Loader",
        [UI_STOPPED] = "PS5 Download Manager wurde beendet",
        [UI_CRASH] = "PS5 Download Manager wurde durch einen Fehler beendet (Signal %d). Log: /data/ps5dm/ps5dm.txt",
    },
    [LANG_RU] = {
        [UI_RUNNING] = "PS5 Download Manager %s запущен. Откройте его на вкладке «Медиа»",
        [UI_RUNNING_IP] = "PS5 Download Manager %s запущен. Вкладка «Медиа» или http://%s:%d на телефоне или ПК",
        [UI_DL_STARTED] = "Загрузка: %s",
        [UI_DL_DONE] = "Загрузка завершена: %s",
        [UI_DL_FAILED] = "Ошибка загрузки: %s. Причина на странице",
        [UI_EXTRACT_DONE] = "Распаковка завершена: %s",
        [UI_EXTRACT_FAILED] = "Ошибка распаковки: %s. Причина на странице",
        [UI_PKG_DONE] = "Установлено: %s",
        [UI_PKG_FAILED] = "Ошибка установки: %s. Причина на странице",
        [UI_CATCH_ADDED] = "Ссылка найдена: %s. Она в загрузках",
        [UI_TOR_DONE] = "Торрент загружен: %s",
        [UI_TOR_FAILED] = "Ошибка торрента: %s. Причина на странице",
        [UI_UPDATING] = "Обновление PS5 Download Manager до %s",
        [UI_UPDATE_MANUAL] = "PS5 Download Manager %s загружен. Отправьте /data/ps5dm/update/PS5-Download-Manager.elf через ваш загрузчик",
        [UI_STOPPED] = "PS5 Download Manager остановлен",
        [UI_CRASH] = "PS5 Download Manager остановлен из-за ошибки (сигнал %d). Журнал: /data/ps5dm/ps5dm.txt",
    },
    [LANG_JA] = {
        [UI_RUNNING] = "PS5 Download Manager %s 実行中。メディアタブから開いてください",
        [UI_RUNNING_IP] = "PS5 Download Manager %s 実行中。メディアタブ、またはスマホやPCで http://%s:%d",
        [UI_DL_STARTED] = "ダウンロード中: %s",
        [UI_DL_DONE] = "ダウンロード完了: %s",
        [UI_DL_FAILED] = "ダウンロード失敗: %s。理由はページで確認してください",
        [UI_EXTRACT_DONE] = "展開完了: %s",
        [UI_EXTRACT_FAILED] = "展開失敗: %s。理由はページで確認してください",
        [UI_PKG_DONE] = "インストール完了: %s",
        [UI_PKG_FAILED] = "インストール失敗: %s。理由はページで確認してください",
        [UI_CATCH_ADDED] = "リンクを見つけました: %s。ダウンロードに追加済みです",
        [UI_TOR_DONE] = "トレントが完了しました: %s",
        [UI_TOR_FAILED] = "トレントが失敗しました: %s。理由はページで確認できます",
        [UI_UPDATING] = "PS5 Download Manager を %s に更新しています",
        [UI_UPDATE_MANUAL] = "PS5 Download Manager %s をダウンロードしました。ローダーで /data/ps5dm/update/PS5-Download-Manager.elf を送信してください",
        [UI_STOPPED] = "PS5 Download Manager を停止しました",
        [UI_CRASH] = "PS5 Download Manager はエラーで停止しました (シグナル %d)。ログ: /data/ps5dm/ps5dm.txt",
    },
};

#ifdef __PROSPERO__
/* The console's language codes, as OmniPad reads them */
static int lang_of_system(int system_lang)
{
    switch (system_lang) {
    case 0: return LANG_JA;
    case 2: case 22: return LANG_FR;  /* France, Canada */
    case 3: case 20: return LANG_ES;  /* Spain, Latin America */
    case 4: return LANG_DE;
    case 7: case 17: return LANG_PT;  /* Portugal, Brazil */
    case 8: return LANG_RU;
    default: return LANG_EN;
    }
}
#endif

static int console_lang(void)
{
    static int lang = -1;
#ifdef __PROSPERO__
    int system_lang;
    if (lang < 0) lang = sceSystemServiceParamGetInt(SYSTEM_PARAM_LANG, &system_lang) == 0 ? lang_of_system(system_lang) : LANG_EN;
#else
    if (lang < 0) lang = LANG_EN;
#endif
    return lang;
}

const char *ui_text(ui_msg_t msg)
{
    return k_text[console_lang()][msg];
}

const char *ui_lang_code(void)
{
    return k_codes[console_lang()];
}
