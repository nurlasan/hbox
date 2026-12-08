/*
 * Хранилище записанных файлов до отправки.
 *
 * На microSD (store_sd.c): часовые файлы лежат до подтверждения сервером, переживают перезагрузку;
 * отправленные остаются на месте ещё 7 дней с атрибутом «только чтение» (при нехватке места удаляются первыми).
 *
 * Файл пишет recorder (create → write/pwrite → close), отправляет uplink (next → read → sent).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Длина файла; файлы начинаются на границе часа UTC. */
#define STORE_FILE_SECONDS 3600

struct store_file;

struct store_info {
	/* начало записи: время esp_timer (мкс) — реальное время подставляется при отправке */
	int64_t start_us;
	/* начало по UTC, если на момент записи время уже было известно, иначе 0 */
	int64_t start_utc;
	const char *ext; /* "mp3" / "m4a" */
	uint32_t size;
	uint32_t crc;
};

/* Префикс имён файлов на карте (id канала); можно звать и до store_init. */
void store_set_channel(const char *channel);
/* false — нет карты (запись не идёт; карту ищем снова при каждом новом файле) */
bool store_init(void);
/* Новый файл. Нет места — выбрасывается самый старый неотправленный (счётчик store_dropped). */
struct store_file *store_create(int64_t start_us, int64_t start_utc, const char *ext);
bool store_write(struct store_file *f, const void *data, size_t len);
/* Перезапись уже записанного (заголовок контейнера). */
bool store_pwrite(struct store_file *f, uint32_t offset, const void *data, size_t len);
/* Файл готов к отправке. */
void store_close(struct store_file *f);
/* Сколько байт файла точно уйдёт на карту (то, что не легло после сбоя записи, отброшено). */
uint32_t store_queued(struct store_file *f);

/* Самый старый готовый к отправке файл или NULL; в info — размер и CRC-32. */
struct store_file *store_next(struct store_info *info);
/* Файл, который сейчас пишется (только mp3 и уже со временем), — для живого потока; info->size — сколько
 * уже точно на карте, столько можно читать. NULL — такого нет. */
struct store_file *store_live(struct store_info *info);
/* Читает и файл, который ещё пишется (до записанного на карту места). */
size_t store_read(struct store_file *f, uint32_t offset, void *buf, size_t len);
/* Сервер подтвердил файл целиком — файл помечается отправленным и хранится 7 дней. */
void store_sent(struct store_file *f);
/*
 * Записанный (не тот, что пишется) файл с началом в [from, to), самый ранний, — и отправленный, и нет:
 * для выдачи по запросу (uplink, push). В info — размер и CRC-32 (считается по карте). Читается
 * store_read до следующего store_find. NULL — такого на карте нет.
 */
struct store_file *store_find(int64_t from, int64_t to, struct store_info *info);

uint32_t store_pending(void);
/* Для сайта, МБ: свободно и всего на карте (0 — карты нет), объём неотправленного. */
void store_space(uint32_t *free_mb, uint32_t *total_mb, uint32_t *pending_mb);
uint32_t store_dropped(void);
/* Стереть карту (FAT заново) по команде с сайта и записать на неё id команды. Запись останавливается;
 * при успехе дальше — только перезагрузка (true), при ошибке запись продолжается (false). */
bool store_format(const char *id);
/* id последнего форматирования с сайта (файл на карте) или ""; false — карты нет, спросить позже */
bool store_format_id(char *out, size_t cap);
