#include "uplink.h"

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <esp_app_desc.h>
#include <esp_attr.h>
#include <esp_heap_caps.h>
#include <esp_mac.h>
#include <esp_ota_ops.h>
#include <esp_rom_crc.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "clock.h"
#include "modem.h"
#include "panic.h"
#include "recorder.h"
#include "store.h"

#define SOCK 0
#define CA_NAME "hbox_ca.pem"
#define CF_NAME "cf_roots.pem"
#define CONFIG_EVERY_S (5 * 60)

extern const char ca_pem_start[] asm("_binary_hbox_ca_pem_start");
extern const char ca_pem_end[] asm("_binary_hbox_ca_pem_end");
extern const char cf_pem_start[] asm("_binary_cf_roots_pem_start");

/* Пути до сервера: напрямую (наш CA) и запасной через Cloudflare (корень GTS Root R4 — им подписан
 * hbox.fabtech.uz; сменит Cloudflare удостоверяющий центр — заменить cf_roots.pem) — обычный HTTPS на 443 с именем,
 * его не режут операторы, которые режут TLS на нестандартный порт по IP (Kcell с 12.11.2026). */
static const struct route {
	const char *host;
	int port;
	int ssl_id;
	const char *name;
	const char *api; /* начало пути API */
} routes[] = {
	{"5.222.76.197", 18443, 1, "direct", "/hbox/v1"},
	{"hbox.fabtech.uz", 443, 2, "cf", "/hbox/v1"},
};
#define ROUTE_FAILS 3 /* столько неудачных соединений подряд — пробуем другой путь */
static int route, route_fails;
static bool cf_ready; /* сертификаты Cloudflare в модеме — без них запасной путь не пробуем */
static const char *fw_version(void);
static char route_want[8] = ""; /* сервер может закрепить путь: "direct" / "cf" */
/* закреплённый путь не соединился ROUTE_FAILS раз подряд — не держимся за него, пока сервер не
 * пришлёт другое значение: иначе устройство не получит и саму отмену закрепления */
static bool pin_failed;

static struct settings *cfg;
/* живой поток: сервер просит досылать текущий файл во время записи (config "live") */
static bool live_on;
/* архив на нашем сервере (config "upload"); выключен — часы остаются на карте и уходят только по запросу */
static bool upload = true;

/*
 * Выдача по запросу прямо на приёмник клиента, минуя наш сервер (config "push_*", server/hbox_server/push.py):
 * часы [from, to) с карты и/или живой поток. Приёмник говорит тем же протоколом файлов, что и наш сервер.
 * Ход — серверу с каждым /config. Ошибки приёмника не трогают связь с нашим сервером: только пауза.
 */
#define PUSH_SSL_ID 3
#define PUSH_CA_NAME "push_ca.pem"
#define PUSH_FAILS 10 /* столько неудач подряд — запрос считается не выполненным */
#define PUSH_PAUSE_US (30 * 1000000LL)
static struct {
	bool on, live, finished;
	char id[12], host[64], path[64], token[72], ca[12];
	int port;
	long from, to;
	/* ход: следующий час; час живого потока, который надо закончить на приёмнике; отдано файлов,
	 * нет на карте, последний код ошибки */
	long next, tail;
	int files, missing, err, fails;
	const char *state;
	int64_t pause_until; /* пауза после ошибки приёмника */
	int64_t scan_at;     /* часы ещё не готовы — карту снова смотреть не раньше */
} push;
/* CRC сертификата приёмника, который сейчас в модеме */
static char push_ca_loaded[12];

/* куда идёт запрос: наш сервер (routes[route]) или приёмник клиента */
enum { TO_SERVER, TO_PUSH };
static int dest = TO_SERVER, sock_dest = -1;
static struct uplink_stats stats = {.state = "modem", .csq = -1};
static void url_safe(char *s);
/* оператор сети (AT+COPS?), для сайта */
static char op[25] = "";
/* IMEI модема (AT+CGSN): по нему плату без токена принимают на сайте */
static char imei[20] = "";
static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
static bool sock_open;
/* nginx закрывает простаивающее соединение через 120 с — заранее открываем новое */
static int64_t sock_used_us;
#define SOCK_IDLE_US (100 * 1000000LL)
/* тело запроса кусками из хранилища; ответ сервера */
static uint8_t chunk[MODEM_SEND_MAX];
static char resp[2048];

void uplink_get_stats(struct uplink_stats *st)
{
	taskENTER_CRITICAL(&mux);
	*st = stats;
	taskEXIT_CRITICAL(&mux);
}

static void set_state(const char *s)
{
	stats.state = s;
}

/* --- модем и TLS --- */

static esp_err_t tls_setup(int i)
{
	const char *name = i ? CF_NAME : CA_NAME;
	esp_err_t err = modem_tls_cert(routes[i].ssl_id, name, i ? cf_pem_start : ca_pem_start, i == 1);

	if (err) {
		printf("HBOX UP cert %s failed\n", name);
	}
	return err;
}

static esp_err_t modem_setup(void)
{
	char line[MODEM_LINE_MAX];
	esp_err_t err;

	set_state("modem");
	err = modem_open();
	if (err) {
		printf("HBOX UP modem not found (%s)\n", esp_err_to_name(err));
		return err;
	}
	if (!imei[0]) {
		/* ML307R: AT+CGSN=1 -> +CGSN: "IMEI" (простой AT+CGSN — серийный номер модуля);
		 * A7670C: AT+CGSN -> IMEI строкой цифр */
		line[0] = '\0';
		if (modem_at("AT+CGSN=1", "+CGSN:", line, 2000) != ESP_OK || !line[0]) {
			modem_at("AT+CGSN", "", line, 2000);
		}
		size_t n = 0;

		for (const char *c = line; *c && n < sizeof(imei) - 1; c++) {
			if (isdigit((unsigned char)*c)) {
				imei[n++] = *c;
			}
		}
		imei[n >= 14 ? n : 0] = '\0'; /* не IMEI, так серийный номер — тоже свой у каждого модема */
		printf("HBOX UP modem IMEI %s\n", imei[0] ? imei : "?");
	}
	set_state("net");
	for (int i = 0;; i++) {
		line[0] = '\0';
		if (modem_at("AT+CEREG?", "+CEREG:", line, 2000) == ESP_OK &&
		    (strstr(line, ",1") || strstr(line, ",5"))) {
			break;
		}
		if (i == 60) {
			printf("HBOX UP no network (%s)\n", line);
			return ESP_ERR_TIMEOUT;
		}
		vTaskDelay(pdMS_TO_TICKS(2000));
	}
	line[0] = '\0';
	if (modem_at("AT+CSQ", "+CSQ:", line, 1000) == ESP_OK) {
		stats.csq = atoi(line + 6);
	}
	/* +COPS: 0,0,"KCELL",7 — имя оператора буквами */
	line[0] = '\0';
	modem_at("AT+COPS=3,0", NULL, NULL, 1000);
	if (modem_at("AT+COPS?", "+COPS:", line, 2000) == ESP_OK) {
		char *a = strchr(line, '"'), *b = a ? strchr(a + 1, '"') : NULL;

		if (b) {
			*b = '\0';
			strlcpy(op, a + 1, sizeof(op));
			url_safe(op);
			printf("HBOX UP operator %s\n", op);
		}
	}
	modem_net_up();

	/* TLS с проверкой сервера: напрямую — по нашему CA, через Cloudflare — по публичным корням.
	 * Без запасного пути работать можно: его сбой не мешает прямому. */
	set_state("tls");
	push_ca_loaded[0] = '\0'; /* модем могли перезапустить — сертификат приёмника загрузим заново */
	for (int i = 0; i < 2; i++) {
		if (tls_setup(i) != ESP_OK) {
			printf("HBOX UP tls setup failed (%s)\n", routes[i].name);
			if (i == 0) {
				return ESP_FAIL;
			}
			cf_ready = false;
		} else if (i == 1) {
			cf_ready = true;
		}
	}
	return ESP_OK;
}

static void sock_close(void)
{
	modem_sock_close(SOCK);
	sock_open = false;
}

static esp_err_t sock_connect(void)
{
	char line[MODEM_LINE_MAX] = "";

	if (sock_open && sock_dest == dest && !modem_sock_closed() &&
	    esp_timer_get_time() - sock_used_us < SOCK_IDLE_US) {
		return ESP_OK;
	}
	sock_close();
	modem_sock_reset();
	if (dest == TO_PUSH) {
		/* приёмник клиента: его сбои не переключают путь до нашего сервера */
		if (modem_sock_open(SOCK, PUSH_SSL_ID, push.host, push.port, line) != ESP_OK) {
			printf("HBOX UP push connect %s:%d failed %s\n", push.host, push.port, line);
			return ESP_FAIL;
		}
		sock_open = true;
		sock_dest = TO_PUSH;
		return ESP_OK;
	}
	for (int i = 0; i < 2; i++) {
		if (route_want[0] && !pin_failed && !strcmp(route_want, routes[i].name)) {
			route = i;
		}
	}
	const struct route *r = &routes[route];

	if (modem_sock_open(SOCK, r->ssl_id, r->host, r->port, line) != ESP_OK) {
		printf("HBOX UP connect failed (%s) %s\n", r->name, line);
		if (++route_fails >= ROUTE_FAILS && (cf_ready || route)) {
			pin_failed = route_want[0] != '\0';
			route = !route;
			route_fails = 0;
			printf("HBOX UP route -> %s\n", routes[route].name);
		}
		return ESP_FAIL;
	}
	route_fails = 0;
	sock_open = true;
	sock_dest = TO_SERVER;
	return ESP_OK;
}

/* --- HTTP поверх сокета --- */

/* Приёмник тела ответа по мере прихода (прошивка — сразу во флеш); false — прервать. */
typedef bool (*http_sink)(const uint8_t *data, size_t len, void *ctx);

/*
 * Запрос с телом из файла хранилища (body_len байт с позиции body_off) или без тела.
 * Ответ — в resp (тело), а если задан sink — тело любой длины потоком в sink.
 * Возвращает код HTTP или -1 при обрыве (принятое до обрыва sink уже получил).
 */
/* esp_timer отправки последнего запроса и прихода заголовков ответа — для часов;
 * contact_us — последний ответ сервера — для перезапуска модема */
static int64_t req_us, ans_us, contact_us;
/* последний раз очередь продвинулась (сервер принял кусок файла) или была пуста — см. STALL_US */
static int64_t progress_us;
static int stalls; /* перезапусков модема подряд из-за стоящей очереди */

static int http_ex(const char *method, const char *path, struct store_file *f, uint32_t body_off,
		   uint32_t body_len, http_sink sink, void *ctx)
{
	char head[1024];
	size_t have = 0, need;
	bool to_push = dest == TO_PUSH;
	const char *host = to_push ? push.host : routes[route].host, *api = to_push ? push.path : routes[route].api;
	int code = -1, n;
	char *body;

	resp[0] = '\0';
	if (sock_connect() != ESP_OK) {
		return -1;
	}
	n = snprintf(head, sizeof(head),
		     "%s %s%s HTTP/1.1\r\nHost: %s\r\nUser-Agent: hbox/%s\r\nAuthorization: Bearer %s\r\n"
		     "Content-Length: %u\r\nContent-Type: application/octet-stream\r\n\r\n",
		     method, strncmp(path, "/hbox/v1", 8) ? "" : api, strncmp(path, "/hbox/v1", 8) ? path : path + 8,
		     host, fw_version(), to_push ? push.token : cfg->token, (unsigned)body_len);
	if (n >= (int)sizeof(head)) {
		return -1;
	}
	req_us = esp_timer_get_time();
	if (modem_sock_send(SOCK, head, n, 30000) != ESP_OK) {
		goto broken;
	}
	/* 8 КБ модем принимает за доли секунды; 10 с без OK — он потерял байты и ждёт остаток */
	for (uint32_t off = 0; off < body_len;) {
		size_t len = store_read(f, body_off + off, chunk,
					body_len - off < sizeof(chunk) ? body_len - off : sizeof(chunk));

		if (!len || modem_sock_send(SOCK, chunk, len, 10000) != ESP_OK) {
			goto broken;
		}
		off += len;
	}

	/* заголовки ответа, затем тело по Content-Length; сервер отвечает сразу — 15 с без ответа значит,
	 * до него дошло не всё (модем потерял кусок), ждать дальше бесполезно */
	while (!(body = strstr(resp, "\r\n\r\n"))) {
		if (have >= sizeof(resp) - 1) {
			goto broken;
		}
		n = modem_sock_recv(resp + have, sizeof(resp) - 1 - have, 15000);
		if (n <= 0) {
			goto broken;
		}
		have += n;
		resp[have] = '\0';
	}
	ans_us = esp_timer_get_time();
	if (sscanf(resp, "HTTP/1.%*d %d", &code) != 1) {
		goto broken;
	}
	if (!to_push) {
		contact_us = ans_us; /* связь с нашим сервером — для перезапуска модема и проверки новой прошивки */
	}
	char *cl = strcasestr(resp, "\r\nContent-Length:");

	body += 4;
	if (sink) {
		/* тело потоком: что пришло вместе с заголовками, и остальное прямо из сокета */
		size_t clen = cl ? strtoul(cl + 17, NULL, 10) : 0, got = have - (body - resp);

		if (got > clen || (code == 200 && got && !sink((uint8_t *)body, got, ctx))) {
			goto broken;
		}
		while (got < clen) {
			n = modem_sock_recv(chunk, clen - got < sizeof(chunk) ? clen - got : sizeof(chunk), 15000);
			if (n <= 0 || (code == 200 && !sink(chunk, n, ctx))) {
				goto broken;
			}
			got += n;
		}
		if (strcasestr(resp, "\r\nConnection: close")) {
			sock_close();
		}
		resp[0] = '\0';
		sock_used_us = esp_timer_get_time();
		return code;
	}
	need = (body - resp) + (cl ? strtoul(cl + 17, NULL, 10) : 0);
	while (have < need && have < sizeof(resp) - 1) {
		n = modem_sock_recv(resp + have, sizeof(resp) - 1 - have, 15000);
		if (n <= 0) {
			goto broken;
		}
		have += n;
		resp[have] = '\0';
	}
	if (strcasestr(resp, "\r\nConnection: close")) {
		sock_close();
	}
	memmove(resp, body, strlen(body) + 1);
	sock_used_us = esp_timer_get_time();
	return code;

broken:
	sock_close();
	resp[0] = '\0';
	return -1;
}

static int http_to(int to, const char *method, const char *path, struct store_file *f, uint32_t body_off,
		   uint32_t body_len)
{
	dest = to;
	return http_ex(method, path, f, body_off, body_len, NULL, NULL);
}

/* запрос к нашему серверу */
static int http(const char *method, const char *path, struct store_file *f, uint32_t body_off,
		uint32_t body_len)
{
	return http_to(TO_SERVER, method, path, f, body_off, body_len);
}

/* --- маленький разбор JSON ответов сервера --- */

static const char *json_value(const char *key)
{
	char pat[40];
	const char *p;

	snprintf(pat, sizeof(pat), "\"%s\":", key);
	p = strstr(resp, pat);
	if (!p) {
		return NULL;
	}
	p += strlen(pat);
	while (*p == ' ') {
		p++;
	}
	return p;
}

static bool json_str(const char *key, char *out, size_t cap)
{
	const char *p = json_value(key), *end;

	if (!p || *p != '"' || !(end = strchr(p + 1, '"')) || (size_t)(end - p - 1) >= cap) {
		return false;
	}
	memcpy(out, p + 1, end - p - 1);
	out[end - p - 1] = '\0';
	return true;
}

static long json_long(const char *key, long def)
{
	const char *p = json_value(key);

	return p && (*p == '-' || (*p >= '0' && *p <= '9')) ? strtol(p, NULL, 10) : def;
}

static int json_bool(const char *key, int def)
{
	const char *p = json_value(key);

	return !p ? def : strncmp(p, "true", 4) == 0 ? 1 : strncmp(p, "false", 5) == 0 ? 0 : def;
}

/* --- обновление прошивки по воздуху (docs/protocol.md) --- */

/* ответ с куском (+ заголовки) обязан влезть в приёмный буфер модема SOCK_RX (16 КБ) целиком */
/* не получилось — следующая попытка не раньше чем через столько */
#define OTA_RETRY_US (10 * 60 * 1000000LL)

static struct {
	char name[24], version[33];
	uint32_t size, crc;
	bool due;
} ota;
static int64_t ota_retry_at;
/* форматирование карты с сайта: id команды (due) и id с карты (что уже сделано) */
static char fmt_due[12], fmt_done[12];
/* перезагрузка с сайта (модем и ESP): id команды переживает перезагрузку — сервер по нему её снимет */
#define REBOOT_MAGIC 0x48425242 /* "HBRB" */
static RTC_NOINIT_ATTR struct {
	uint32_t magic;
	char id[12];
} reboot_done;
static char reboot_due[12];
static bool fmt_read;
/* версия, которая не запустилась и откатилась загрузчиком, — её не ставим снова */
static char fw_bad[33];

/* для строки запроса: только [A-Za-z0-9._-] */
static void url_safe(char *s)
{
	for (; *s; s++) {
		if (!isalnum((unsigned char)*s) && !strchr("._-", *s)) {
			*s = '_';
		}
	}
}

static const char *fw_version(void)
{
	static char v[33];

	if (!v[0]) {
		strlcpy(v, esp_app_get_description()->version, sizeof(v));
		url_safe(v);
	}
	return v;
}

static void ota_init(void)
{
	const esp_partition_t *bad = esp_ota_get_last_invalid_partition();
	esp_app_desc_t d;

	if (bad && esp_ota_get_partition_description(bad, &d) == ESP_OK) {
		strlcpy(fw_bad, d.version, sizeof(fw_bad));
		url_safe(fw_bad);
	}
	printf("HBOX UP firmware %s%s%s\n", fw_version(), fw_bad[0] ? ", rolled back from " : "", fw_bad);
}

/* Сервер ответил — новая прошивка работает, откат больше не нужен. */
static void ota_mark_valid(void)
{
	static bool done;
	esp_ota_img_states_t st;

	if (done) {
		return;
	}
	done = true;
	if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &st) == ESP_OK &&
	    st == ESP_OTA_IMG_PENDING_VERIFY) {
		esp_ota_mark_app_valid_cancel_rollback();
		printf("HBOX UP firmware %s confirmed\n", fw_version());
	}
}

/* Из ответа на /config: есть ли прошивка новее нашей. */
static void ota_check(void)
{
	char crc[12];

	ota.due = false;
	if (!json_str("ota_version", ota.version, sizeof(ota.version)) ||
	    !json_str("ota_name", ota.name, sizeof(ota.name)) || !json_str("ota_crc", crc, sizeof(crc))) {
		return;
	}
	url_safe(ota.version);
	ota.size = json_long("ota_size", 0);
	ota.crc = strtoul(crc, NULL, 16);
	ota.due = ota.size && strcmp(ota.version, fw_version()) && strcmp(ota.version, fw_bad) &&
		  esp_timer_get_time() >= ota_retry_at;
}

/* блок прошивки с своей CRC (сервер, ?blocks=1): испорченный модемом блок не попадает во флеш */
#define OTA_BLOCK 32768
#define OTA_BLOCKS_MAX 64

struct ota_dl {
	esp_ota_handle_t h;
	uint32_t off, crc; /* записано во флеш (по границе блока) и CRC записанного */
	uint32_t fill;     /* принято в buf текущего блока */
	uint8_t *buf;
	uint32_t blocks[OTA_BLOCKS_MAX];
};

static bool ota_sink(const uint8_t *data, size_t len, void *ctx)
{
	struct ota_dl *d = ctx;

	while (len) {
		uint32_t block = ota.size - d->off < OTA_BLOCK ? ota.size - d->off : OTA_BLOCK;
		uint32_t n = block - d->fill < len ? block - d->fill : len;

		if (!block) {
			return false; /* лишние байты сверх образа */
		}
		memcpy(d->buf + d->fill, data, n);
		d->fill += n;
		data += n;
		len -= n;
		if (d->fill < block) {
			continue;
		}
		uint32_t want = d->blocks[d->off / OTA_BLOCK];

		d->fill = 0;
		if (esp_rom_crc32_le(0, d->buf, block) != want) {
			printf("HBOX UP ota block at %lu damaged\n", (unsigned long)d->off);
			return false;
		}
		if (esp_ota_write(d->h, d->buf, block) != ESP_OK) {
			return false;
		}
		d->crc = esp_rom_crc32_le(d->crc, d->buf, block);
		d->off += block;
		if (d->off % (128 * 1024) == 0) {
			printf("HBOX UP ota %lu/%lu KB\n", (unsigned long)d->off / 1024, (unsigned long)ota.size / 1024);
		}
	}
	return true;
}

/* CRC блоков с сервера; false — не получили */
static bool ota_blocks(struct ota_dl *d)
{
	char path[96];
	const char *p = resp;
	uint32_t n = (ota.size + OTA_BLOCK - 1) / OTA_BLOCK;

	if (n > OTA_BLOCKS_MAX) {
		return false;
	}
	snprintf(path, sizeof(path), "/hbox/v1/firmware/%s?blocks=1", ota.name);
	if (http("GET", path, NULL, 0, 0) != 200) {
		return false;
	}
	for (uint32_t i = 0; i < n; i++) {
		char *end;

		d->blocks[i] = strtoul(p, &end, 16);
		if (end == p || (i + 1 < n && *end != ',')) {
			return false;
		}
		p = end + 1;
	}
	return true;
}

/*
 * Скачать одним запросом (испорченный блок или обрыв — остаток с начала блока), проверить и
 * перезагрузиться в новую прошивку. Возврат — только при ошибке.
 */
static void ota_run(void)
{
	const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
	static struct ota_dl d;
	int64_t t0 = esp_timer_get_time();
	char path[96];
	int stuck = 0;

	ota.due = false;
	ota_retry_at = esp_timer_get_time() + OTA_RETRY_US;
	if (!part || ota.size > part->size) {
		printf("HBOX UP ota %s: no room (%lu B)\n", ota.version, (unsigned long)ota.size);
		return;
	}
	memset(&d, 0, sizeof(d));
	if (!ota_blocks(&d)) {
		printf("HBOX UP ota %s: no block list\n", ota.version);
		return;
	}
	d.buf = heap_caps_malloc(OTA_BLOCK, MALLOC_CAP_SPIRAM);
	d.buf = d.buf ? d.buf : malloc(OTA_BLOCK);
	if (!d.buf || esp_ota_begin(part, ota.size, &d.h) != ESP_OK) {
		printf("HBOX UP ota %s: begin failed\n", ota.version);
		free(d.buf);
		return;
	}
	set_state("ota");
	printf("HBOX UP ota %s -> %s, %lu B\n", fw_version(), ota.version, (unsigned long)ota.size);
	while (d.off < ota.size) {
		uint32_t from = d.off;
		int code;

		/* 10 раз подряд ни блока — связь не та, попробуем позже */
		if (stuck == 10) {
			printf("HBOX UP ota gave up at %lu\n", (unsigned long)d.off);
			goto fail;
		}
		d.fill = 0;
		snprintf(path, sizeof(path), "/hbox/v1/firmware/%s?offset=%lu&len=%lu", ota.name,
			 (unsigned long)d.off, (unsigned long)(ota.size - d.off));
		dest = TO_SERVER;
		code = http_ex("GET", path, NULL, 0, 0, ota_sink, &d);
		stuck = d.off > from ? 0 : stuck + 1;
		if (d.off < ota.size) {
			printf("HBOX UP ota broke (%d) at %lu (+%lu)\n", code, (unsigned long)d.off,
			       (unsigned long)(d.off - from));
			vTaskDelay(pdMS_TO_TICKS(1000));
		}
	}
	if (d.crc != ota.crc) {
		printf("HBOX UP ota crc %08lx != %08lx\n", (unsigned long)d.crc, (unsigned long)ota.crc);
		goto fail;
	}
	free(d.buf);
	/* esp_ota_end ещё раз проверяет образ (контрольная сумма и SHA-256 внутри) */
	if (esp_ota_end(d.h) != ESP_OK || esp_ota_set_boot_partition(part) != ESP_OK) {
		printf("HBOX UP ota image rejected\n");
		return;
	}
	printf("HBOX UP ota done in %.0f s, restarting into %s\n", (esp_timer_get_time() - t0) / 1e6,
	       ota.version);
	vTaskDelay(pdMS_TO_TICKS(500));
	esp_restart();

fail:
	esp_ota_abort(d.h);
	free(d.buf);
}

/* --- настройки и файлы --- */

/* Из ответа на /config: запрос выдачи на приёмник клиента. Новый id — ход с начала. */
static void push_check(void)
{
	char id[sizeof(push.id)] = "";

	if (!json_str("push", id, sizeof(id)) || !id[0]) {
		if (push.on) {
			printf("HBOX UP push %s: off\n", push.id);
		}
		push.on = false;
		return;
	}
	bool fresh = strcmp(id, push.id) != 0;

	if (fresh) {
		memset(&push, 0, sizeof(push));
		strcpy(push.id, id);
		push.state = "run";
	}
	push.on = json_str("push_host", push.host, sizeof(push.host)) &&
		  json_str("push_path", push.path, sizeof(push.path)) &&
		  json_str("push_token", push.token, sizeof(push.token)) && json_str("push_ca", push.ca, sizeof(push.ca));
	push.port = json_long("push_port", 443);
	push.from = json_long("push_from", 0);
	push.to = json_long("push_to", 0);
	push.live = json_bool("push_live", 0) == 1;
	if (!push.on) {
		printf("HBOX UP push %s: bad command\n", id);
		return;
	}
	if (fresh) {
		push.next = push.from;
		printf("HBOX UP push %s -> %s:%d%s, %ld..%ld%s\n", id, push.host, push.port, push.path, push.from, push.to,
		       push.live ? ", live" : "");
	}
}

/* Настройки; заодно состояние устройства для сайта. Возвращает, через сколько секунд спросить снова. */
static int fetch_config(void)
{
	char channel[sizeof(cfg->channel)], format[8], t[32], path[768];
	struct recorder_stats rec;
	uint32_t sd_free, sd_total, pending_mb;
	int code;

	recorder_get_stats(&rec);
	store_space(&sd_free, &sd_total, &pending_mb);
	snprintf(path, sizeof(path),
		 "/hbox/v1/config?rec=%d&files=%lu&pending=%lu&dropped=%lu&overflows=%lu&rec_errors=%lu"
		 "&cpu=%lu&csq=%d&up_errors=%lu&sent=%lu&kbps=%lu&uptime=%lld&reset=%d"
		 "&sd_free=%lu&sd_total=%lu&pending_mb=%lu&fw=%s&fw_bad=%s&op=%s&imei=%s",
		 rec.recording, (unsigned long)rec.files, (unsigned long)store_pending(),
		 (unsigned long)store_dropped(), (unsigned long)rec.overflows, (unsigned long)rec.errors,
		 (unsigned long)rec.cpu10 / 10, stats.csq, (unsigned long)stats.errors,
		 (unsigned long)stats.sent_files, (unsigned long)stats.kbps10 / 10,
		 esp_timer_get_time() / 60000000, (int)esp_reset_reason(), (unsigned long)sd_free,
		 (unsigned long)sd_total, (unsigned long)pending_mb, fw_version(), fw_bad, op, imei);
	if (!fmt_read) {
		fmt_read = store_format_id(fmt_done, sizeof(fmt_done));
		url_safe(fmt_done);
	}
	if (panic_last()[0]) {
		size_t n = strlen(path);

		snprintf(path + n, sizeof(path) - n, "&panic=%s", panic_last());
	}
	if (reboot_done.magic == REBOOT_MAGIC && reboot_done.id[sizeof(reboot_done.id) - 1] == '\0') {
		size_t n = strlen(path);

		snprintf(path + n, sizeof(path) - n, "&rebooted=%s", reboot_done.id);
	}
	if (fmt_done[0]) {
		size_t n = strlen(path);

		snprintf(path + n, sizeof(path) - n, "&sd_fmt=%s", fmt_done);
	}
	if (push.id[0] && push.state) {
		size_t n = strlen(path);

		snprintf(path + n, sizeof(path) - n, "&push=%s&push_state=%s&push_files=%d&push_missing=%d&push_err=%d",
			 push.id, push.state, push.files, push.missing, push.err);
	}
	code = http("GET", path, NULL, 0, 0);

	if (code != 200) {
		printf("HBOX UP config failed (%d) %s\n", code, code == 401 ? "- wrong token" : "");
		return 0;
	}
	ota_mark_valid();
	ota_check();
	panic_reported();
	/* время — с сервера при каждом запросе: AT+CCLK у ML307R отдаёт UTC с поясом, а по
	 * документации должно быть местное, — такому не доверяем */
	if (json_str("time", t, sizeof(t))) {
		bool first = !clock_valid();

		if (clock_set_iso(t, req_us, ans_us) && first) {
			printf("HBOX UP time from server %s\n", t);
		}
	}
	struct settings s = *cfg;

	char want[sizeof(route_want)] = "";

	json_str("route", want, sizeof(want));
	if (strcmp(want, route_want)) {
		strcpy(route_want, want);
		pin_failed = false;
		printf("HBOX UP route set by server: %s\n", want[0] ? want : "auto");
	}
	if (json_str("channel", channel, sizeof(channel))) {
		strcpy(s.channel, channel);
	}
	if (json_str("format", format, sizeof(format)) && strlen(format) < sizeof(s.format)) {
		strcpy(s.format, format);
	}
	s.bitrate = json_long("bitrate", s.bitrate);
	s.record = json_bool("record", s.record);
	if (live_on != (json_bool("live", 0) == 1)) {
		live_on = !live_on;
		printf("HBOX UP live stream %s\n", live_on ? "on" : "off");
	}
	if (upload != (json_bool("upload", 1) == 1)) {
		upload = !upload;
		printf("HBOX UP archive on server %s\n", upload ? "on" : "off");
	}
	push_check();
	if (!json_str("reboot", reboot_due, sizeof(reboot_due)) ||
	    (reboot_done.magic == REBOOT_MAGIC && !strcmp(reboot_due, reboot_done.id))) {
		reboot_due[0] = '\0';
	}
	if (!json_str("format_sd", fmt_due, sizeof(fmt_due)) || !strcmp(fmt_due, fmt_done)) {
		fmt_due[0] = '\0';
	}
	if (memcmp(&s, cfg, sizeof(s)) != 0) {
		*cfg = s;
		settings_save(cfg);
		store_set_channel(cfg->channel);
		printf("HBOX UP config channel=%s format=%s bitrate=%d record=%d\n", s.channel, s.format,
		       s.bitrate, s.record);
	}
	recorder_configure(cfg->format, cfg->bitrate, cfg->record);
	/* сервер знает расписание и говорит, когда спросить снова (к смене пауза/запись) */
	long recheck = json_long("recheck", CONFIG_EVERY_S);

	return recheck < 5 ? 5 : recheck > CONFIG_EVERY_S ? CONFIG_EVERY_S : recheck;
}

/* Плата без токена просится на сервер по IMEI и MAC; когда её примут на сайте, сервер отдаёт токен.
 * Код HTTP: 200 — токен сохранён, 202 — ждём. */
static int register_device(void)
{
	char path[160], token[sizeof(cfg->token)];
	uint8_t mac[6] = {0};
	int code;

	esp_efuse_mac_get_default(mac);
	snprintf(path, sizeof(path), "/hbox/v1/register?imei=%s&mac=%02x%02x%02x%02x%02x%02x&fw=%s", imei, mac[0],
		 mac[1], mac[2], mac[3], mac[4], mac[5], fw_version());
	code = http("GET", path, NULL, 0, 0);
	if (code == 200 && json_str("token", token, sizeof(token)) && token[0]) {
		strcpy(cfg->token, token);
		cfg->channel[0] = '\0';
		settings_save(cfg);
		printf("HBOX UP registered: token saved\n");
	} else if (code == 202) {
		printf("HBOX UP waiting for approval on the site: IMEI %s MAC %02x%02x%02x%02x%02x%02x\n", imei,
		       mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
	} else {
		printf("HBOX UP register failed (%d)\n", code);
	}
	return code;
}

/* <канал>_YYYYMMDD_HHMMSS.<ext>; false — времени ещё нет */
static bool file_name(const struct store_info *info, char *out, size_t cap)
{
	time_t t = info->start_utc ? info->start_utc : clock_at(info->start_us);
	struct tm tm;

	if (!t || !cfg->channel[0]) {
		return false;
	}
	gmtime_r(&t, &tm);
	snprintf(out, cap, "%s_%04d%02d%02d_%02d%02d%02d.%s", cfg->channel, tm.tm_year + 1900,
		 tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, info->ext);
	return true;
}


/* Тело одного PUT: ~30 с отправки. Кусок, испорченный модемом, сервер выбрасывает целиком (upto).
 * При живом потоке — меньше: между кусками очереди досылается живой звук, задержка не растёт. */
#define PART_BYTES (1024 * 1024)
#define PART_BYTES_LIVE (128 * 1024)
/* живой кусок: не меньше (~1 с звука, меньше — накладные на запрос) и не больше за раз */
#define LIVE_MIN (16 * 1024)
#define LIVE_MAX (256 * 1024)

static int64_t config_at;

/* Настройки, если пора, — и между кусками часового файла. 1 — спросили, 0 — не пора, -1 — ошибка. */
static int config_if_due(void)
{
	if (esp_timer_get_time() < config_at) {
		return 0;
	}
	set_state("idle");
	int recheck = fetch_config();

	if (!recheck) {
		return -1;
	}
	config_at = esp_timer_get_time() + recheck * 1000000LL;
	return 1;
}

/* *crc дополняется CRC-32 байт файла [off, off + len). */
static bool crc_range(struct store_file *f, uint32_t *crc, uint32_t off, uint32_t len)
{
	while (len) {
		size_t n = store_read(f, off, chunk, len < sizeof(chunk) ? len : sizeof(chunk));

		if (!n) {
			return false;
		}
		*crc = esp_rom_crc32_le(*crc, chunk, n);
		off += n;
		len -= n;
	}
	return true;
}

/*
 * Сколько из принятого сервером совпадает с файлом: сервер присылает CRC начала файла в нескольких
 * точках ("check": "смещение:crc,..."), берём последнюю совпавшую (в *crc_at — CRC до неё).
 * Модем изредка теряет байты — хвост на сервере тогда испорчен.
 */
static long verified_size(struct store_file *f, long size, uint32_t *crc_at)
{
	char check[320], *p = check, *end;
	uint32_t crc = 0, pos = 0;
	long good = 0;

	*crc_at = 0;
	if (size <= 0) {
		return 0;
	}
	if (!json_str("check", check, sizeof(check))) {
		return crc_range(f, crc_at, 0, size) ? size : 0;
	}
	while (*p) {
		unsigned long off = strtoul(p, &end, 10);

		if (*end != ':' || off > (unsigned long)size) {
			break;
		}
		uint32_t want = strtoul(end + 1, &end, 16);

		if (!crc_range(f, &crc, pos, off - pos)) {
			break;
		}
		pos = off;
		if (crc == want) {
			good = off;
			*crc_at = crc;
		}
		p = *end == ',' ? end + 1 : end;
	}
	return good;
}

/* Приёмник клиента не ответил как надо: пауза, после PUSH_FAILS подряд — запрос не выполнен. */
static void push_failed(int code)
{
	push.err = code;
	push.pause_until = esp_timer_get_time() + PUSH_PAUSE_US;
	if (++push.fails >= PUSH_FAILS && !push.live) {
		printf("HBOX UP push %s: gave up (%d)\n", push.id, code);
		push.state = "fail";
		push.finished = true;
		config_at = 0; /* сообщить серверу сразу */
	}
}

static char push_pem[4100];
static size_t push_pem_len;

static bool pem_sink(const uint8_t *data, size_t len, void *ctx)
{
	if (push_pem_len + len >= sizeof(push_pem)) {
		return false;
	}
	memcpy(push_pem + push_pem_len, data, len);
	push_pem_len += len;
	return true;
}

/* Сертификат CA приёмника — с нашего сервера, в модем (TLS-профиль PUSH_SSL_ID), если он ещё не тот. */
static bool push_ca_ready(void)
{
	if (!strcmp(push.ca, push_ca_loaded)) {
		return true;
	}
	push_pem_len = 0;
	dest = TO_SERVER;
	int code = http_ex("GET", "/hbox/v1/push/ca", NULL, 0, 0, pem_sink, NULL);

	push_pem[push_pem_len] = '\0';
	if (code != 200 || esp_rom_crc32_le(0, (uint8_t *)push_pem, push_pem_len) != strtoul(push.ca, NULL, 16)) {
		printf("HBOX UP push ca failed (%d, %u B)\n", code, (unsigned)push_pem_len);
		return false;
	}
	sock_close(); /* сертификат — при закрытом соединении */
	if (modem_tls_cert(PUSH_SSL_ID, PUSH_CA_NAME, push_pem, true) != ESP_OK) {
		printf("HBOX UP push ca: modem refused\n");
		return false;
	}
	strcpy(push_ca_loaded, push.ca);
	return true;
}

/* можно ли сейчас к приёмнику клиента */
static bool push_ready(void)
{
	if (!push.on || esp_timer_get_time() < push.pause_until) {
		return false;
	}
	if (!push_ca_ready()) {
		push_failed(-1);
		return false;
	}
	return true;
}

/* Живой поток: текущий файл досылается по мере записи — на наш сервер (live_on) или на приёмник клиента
 * (push.live); live_off — сколько из него есть у получателя (-1 — спросить, LONG_MAX — получатель его не
 * берёт), live_crc — CRC-32 этих байт. Тот же файл в конце часа уходит обычной отправкой с этого места. */
static struct store_file *live_f;
static int64_t live_start;
static long live_off = -1;
static uint32_t live_crc;
static int live_to = -1;

/* 1 — кусок отправлен, 0 — нечего слать, -1 — ошибка связи с нашим сервером */
static int live_step(void)
{
	struct store_info info;
	char name[96], path[256];
	int code, to = push.on && push.live ? TO_PUSH : live_on ? TO_SERVER : -1;

	if (to < 0 || (to == TO_PUSH && !push_ready())) {
		return 0;
	}
	struct store_file *f = store_live(&info);

	if (!f || !file_name(&info, name, sizeof(name))) {
		return 0;
	}
	if (f != live_f || info.start_utc != live_start || to != live_to) {
		/* новый час: прежний живой час на приёмнике закончить обычной отправкой (push_step) */
		if (live_to == TO_PUSH && to == TO_PUSH && live_start && live_start != info.start_utc) {
			push.tail = live_start;
		}
		live_f = f;
		live_start = info.start_utc;
		live_to = to;
		live_off = -1;
	}
	if (live_off < 0) {
		snprintf(path, sizeof(path), "/hbox/v1/files/%s", name);
		code = http_to(to, "GET", path, NULL, 0, 0);
		if (code != 200) {
			printf("HBOX UP live status %s failed (%d)\n", name, code);
			if (to == TO_PUSH) {
				push_failed(code);
				return 0;
			}
			return -1;
		}
		long size = json_long("size", 0);

		if (json_bool("done", 0) == 1) {
			live_off = LONG_MAX;
			return 0;
		}
		if (size < 0 || size > (long)info.size) {
			size = 0;
		}
		live_off = verified_size(f, size, &live_crc);
	}
	if (live_off == LONG_MAX || (long)info.size - live_off < LIVE_MIN) {
		return 0;
	}
	uint32_t len = info.size - live_off < LIVE_MAX ? info.size - live_off : LIVE_MAX, upto = live_crc;

	if (!crc_range(f, &upto, live_off, len)) {
		live_off = -1;
		return 0;
	}
	set_state("live");
	snprintf(path, sizeof(path), "/hbox/v1/files/%s?offset=%ld&upto=%08lx", name, live_off,
		 (unsigned long)upto);
	code = http_to(to, "PUT", path, f, live_off, len);
	if (code != 200 || (json_bool("done", 0) != 1 && json_long("size", -1) != live_off + (long)len)) {
		printf("HBOX UP live %s failed (%d) at %ld %s\n", name, code, live_off, resp);
		live_off = -1;
		if (to == TO_PUSH) {
			push_failed(code);
			return 0;
		}
		return code == 200 || code == 422 ? 0 : -1;
	}
	live_off = json_bool("done", 0) == 1 ? LONG_MAX : live_off + (long)len;
	live_crc = upto;
	if (to == TO_PUSH) {
		push.fails = 0;
		push.err = 0;
	}
	taskENTER_CRITICAL(&mux);
	stats.sent_kb += len / 1024;
	taskEXIT_CRITICAL(&mux);
	return 1;
}

/* код последнего неудачного запроса send_file — для хода выдачи */
static int send_code;

/* Отправляет файл получателю to кусками по PART_BYTES до конца или до первой ошибки. true — получатель принял
 * файл целиком. */
static bool send_file(struct store_file *f, const struct store_info *info, int to)
{
	char name[96], path[256], id[sizeof(push.id)];
	int64_t t0 = esp_timer_get_time();
	uint32_t crc;
	long size, start;
	int code;

	strcpy(id, push.id);
	send_code = 0;
	file_name(info, name, sizeof(name));
	snprintf(path, sizeof(path), "/hbox/v1/files/%s", name);
	code = http_to(to, "GET", path, NULL, 0, 0);
	if (code != 200) {
		printf("HBOX UP status %s failed (%d)\n", name, code);
		send_code = code;
		return false;
	}
	if (json_bool("done", 0) == 1) {
		return true;
	}
	size = json_long("size", 0);
	if (size < 0 || size > (long)info->size) {
		size = 0;
	}
	if (f == live_f && to == live_to && info->start_utc == live_start && live_off == size) {
		/* почти весь файл ушёл живым потоком — сверять с картой нечего */
		start = size;
		crc = live_crc;
	} else {
		start = verified_size(f, size, &crc);
	}
	if (start != size) {
		printf("HBOX UP %s: server has %ld, matches up to %ld\n", name, size, start);
	}
	for (size = start;;) {
		uint32_t part = live_on || (push.on && push.live) ? PART_BYTES_LIVE : PART_BYTES;
		uint32_t len = info->size - size < part ? info->size - size : part;
		uint32_t upto = crc;

		if (!crc_range(f, &upto, size, len)) {
			printf("HBOX UP %s: read failed at %ld\n", name, size);
			return false;
		}
		set_state(to == TO_PUSH ? "push" : "send");
		snprintf(path, sizeof(path), "/hbox/v1/files/%s?offset=%ld&total=%lu&crc=%08lx&upto=%08lx",
			 name, size, (unsigned long)info->size, (unsigned long)info->crc, (unsigned long)upto);
		code = http_to(to, "PUT", path, f, size, len);
		/* 422 — кусок испорчен по дороге и выброшен сервером; обрыв, 409 — снова со статуса */
		if (code != 200) {
			printf("HBOX UP send %s failed (%d) at %ld %s\n", name, code, size, resp);
			send_code = code;
			return false;
		}
		if (json_bool("done", 0) == 1) {
			break;
		}
		if (json_long("size", -1) != size + (long)len) {
			printf("HBOX UP %s: server size mismatch %s\n", name, resp);
			send_code = code;
			return false;
		}
		size += len;
		if (to == TO_SERVER) {
			progress_us = esp_timer_get_time();
			stalls = 0;
		}
		crc = upto;
		/* новая прошивка — прервать файл (докачается после), обновиться; между кусками — живой звук;
		 * выдачу на приёмник отменили или заменили — бросить */
		if (config_if_due() < 0 || ota.due || live_step() < 0 ||
		    (to == TO_PUSH && (!push.on || strcmp(id, push.id)))) {
			return false;
		}
	}
	double sec = (esp_timer_get_time() - t0) / 1e6;

	taskENTER_CRITICAL(&mux);
	stats.sent_files++;
	stats.sent_kb += (info->size - start) / 1024;
	stats.kbps10 = sec > 0 ? (info->size - start) / 102.4 / sec : 0;
	taskEXIT_CRITICAL(&mux);
	printf("HBOX UP sent %s %lu B (from %ld) in %.1f s = %.1f KB/s%s\n", name, (unsigned long)info->size, start, sec,
	       (info->size - start) / 1024.0 / sec, to == TO_PUSH ? " to receiver" : "");
	return true;
}

/* часов (по началу часа) в [a, b) — сколько нет на карте между отданными файлами */
static int hours_between(long a, long b)
{
	a = (a + 3599) / 3600 * 3600;
	return b > a ? (b - a + 3599) / 3600 : 0;
}

/* Один файл выдачи на приёмник клиента: часы [from, to) по порядку, затем закончить живой час.
 * 1 — отдан файл, 0 — нечего (или пауза после ошибки). */
static int push_step(void)
{
	struct store_info info;
	struct store_file *f;
	bool tail = false;

	if (!push.on || push.finished || esp_timer_get_time() < push.pause_until ||
	    esp_timer_get_time() < push.scan_at) {
		return 0;
	}
	if (push.tail) {
		/* живой час кончился — на приёмнике он ещё без конца; пока пишется, store_find его не видит */
		struct store_info cur;

		f = store_find(push.tail, push.tail + 1, &info);
		if (!f) {
			if (!store_live(&cur) || cur.start_utc != push.tail) {
				push.tail = 0;
			}
			push.scan_at = esp_timer_get_time() + 10 * 1000000LL; /* карту не перебирать без конца */
			return 0;
		}
		tail = true;
	} else if (push.next < push.to) {
		f = store_find(push.next, push.to, &info);
		if (!f) {
			/* конец диапазона ещё не наступил — часы могут ещё записаться: ждать */
			if (clock_now() && clock_now() < push.to) {
				push.scan_at = esp_timer_get_time() + 60 * 1000000LL;
				return 0;
			}
			push.missing += hours_between(push.next, push.to);
			push.next = push.to;
			return 0;
		}
	} else {
		if (!push.live) {
			push.finished = true;
			push.state = "done";
			config_at = 0; /* сообщить серверу сразу */
			printf("HBOX UP push %s done: %d files, %d hours missing\n", push.id, push.files, push.missing);
		} else if (strcmp(push.state, "live")) {
			push.state = "live";
			config_at = 0;
		}
		return 0;
	}
	if (!push_ready()) {
		return 0;
	}
	char id[sizeof(push.id)];

	strcpy(id, push.id);
	if (!send_file(f, &info, TO_PUSH)) {
		/* прервали ради обновления или запрос заменили — это не ошибка приёмника */
		if (!ota.due && push.on && !strcmp(id, push.id)) {
			push_failed(send_code ? send_code : -1);
		}
		return 0;
	}
	push.fails = 0;
	push.err = 0;
	if (tail) {
		push.tail = 0;
		return 1;
	}
	push.missing += hours_between(push.next, info.start_utc / 3600 * 3600);
	push.files++;
	push.next = info.start_utc + 1;
	return 1;
}

/* Сервер молчит столько — перезапускаем модем: зависший TLS (+MIPOPEN: 0,753) он сам не отпускает,
 * а перезагрузка ESP модем не трогает. */
#define MODEM_REBOOT_US (10LL * 60 * 1000000)
#define FW_PROBATION_US (15LL * 60 * 1000000)
/* Сторож: сервер молчит столько (перезапуски модема не помогли или задача отправки где-то застряла) —
 * перезагружаем ESP. Раньше в таком случае помогало только выключить питание (hbox-b3m). */
#define STUCK_RESTART_US (30LL * 60 * 1000000)
/* Сервер отвечает, а очередь стоит: связь есть, но данные почти не идут (hbox-3 10.12: <1 КБ/с,
 * обрывы и откаты по кругу 6 ч) — перезапуск модема; не помогло STALL_TRIES раз — перезагрузка ESP. */
#define STALL_US (30LL * 60 * 1000000)
#define STALL_TRIES 2

static void watchdog(void *arg)
{
	int64_t now = esp_timer_get_time(), last = contact_us; /* 0 — с включения ни разу */

	if (now - last >= STUCK_RESTART_US) {
		printf("HBOX UP no server for %lld min: restarting ESP\n", (long long)((now - last) / 60000000));
		esp_restart();
	}
}

static bool fw_pending(void)
{
	esp_ota_img_states_t st;

	return esp_ota_get_state_partition(esp_ota_get_running_partition(), &st) == ESP_OK &&
	       st == ESP_OTA_IMG_PENDING_VERIFY;
}

static void task(void *arg)
{
	int failures = 0;
	bool ready = false;
	int64_t reboot_us = 0;

	for (;;) {
		if (!ready || failures >= 5) {
			int64_t now = esp_timer_get_time();

			/* новая прошивка не связалась с сервером за 15 мин — перезагрузка, загрузчик вернёт прежнюю */
			if (!contact_us && now >= FW_PROBATION_US && fw_pending()) {
				printf("HBOX UP new firmware %s: no server for 15 min, rollback\n", fw_version());
				esp_restart();
			}

			if (now - contact_us >= MODEM_REBOOT_US && now - reboot_us >= MODEM_REBOOT_US) {
				printf("HBOX UP no server for %lld min: modem reboot\n",
				       (long long)((now - contact_us) / 60000000));
				modem_at("AT+CFUN=1,1", NULL, NULL, 5000);
				vTaskDelay(pdMS_TO_TICKS(15000));
				reboot_us = now;
			}
			sock_open = false;
			ready = modem_setup() == ESP_OK;
			failures = 0;
			if (!ready) {
				vTaskDelay(pdMS_TO_TICKS(10000));
				continue;
			}
			config_at = 0;
		}
		if (!cfg->token[0]) {
			/* токена нет — просимся по IMEI (или t <токен> в консоли) */
			if (!imei[0]) {
				set_state("token");
				printf("HBOX UP no token and no IMEI: type t <token> in the console\n");
				ready = false; /* IMEI спросим заново */
			} else {
				set_state("register");
				int code = register_device();

				if (code < 0) {
					failures++;
				}
				if (cfg->token[0]) {
					config_at = 0;
					continue;
				}
			}
			vTaskDelay(pdMS_TO_TICKS(30000));
			continue;
		}
		int got = config_if_due();

		if (got < 0) {
			failures++;
			stats.errors++;
			vTaskDelay(pdMS_TO_TICKS(5000));
			continue;
		}
		if (got > 0) {
			failures = 0;
		}
		if (ota.due) {
			ota_run(); /* вернулась — не вышло, следующая попытка через OTA_RETRY_US */
			continue;
		}
		if (reboot_due[0]) {
			/* перезагрузка с сайта: сначала модем (перезагрузка ESP его не трогает), потом ESP */
			printf("HBOX UP reboot by server (%s): modem and ESP\n", reboot_due);
			url_safe(reboot_due);
			strlcpy(reboot_done.id, reboot_due, sizeof(reboot_done.id));
			reboot_done.magic = REBOOT_MAGIC;
			modem_at("AT+CFUN=1,1", NULL, NULL, 5000);
			vTaskDelay(pdMS_TO_TICKS(2000));
			esp_restart();
		}
		if (fmt_due[0]) {
			/* стереть карту по команде с сайта; на карте останется id — сервер по нему снимет команду */
			set_state("format");
			if (store_format(fmt_due)) {
				printf("HBOX UP SD formatted by server, restarting\n");
				vTaskDelay(pdMS_TO_TICKS(500));
				esp_restart();
			}
			fmt_due[0] = '\0'; /* не вышло — повторим со следующими настройками */
		}

		/* сначала живой звук, очередь — когда он догнан */
		int live = live_step();

		if (live < 0) {
			failures++;
			stats.errors++;
			vTaskDelay(pdMS_TO_TICKS(5000));
			continue;
		}
		if (live > 0) {
			failures = 0;
			continue;
		}
		/* выдача по запросу на приёмник клиента — раньше очереди на наш сервер */
		if (push_step() > 0) {
			continue;
		}

		struct store_info info;
		struct store_file *f = store_next(&info);

		char name[96];

		if (!f || !file_name(&info, name, sizeof(name))) {
			/* нечего слать или ещё нет времени/канала для имени файла */
			set_state("idle");
			progress_us = esp_timer_get_time();
			vTaskDelay(pdMS_TO_TICKS(2000));
			continue;
		}
		/* очередь стоит при живом сервере — перезапуск модема, затем ESP */
		int64_t now_us = esp_timer_get_time();

		if (!progress_us) {
			progress_us = now_us;
		}
		if (now_us - progress_us >= STALL_US) {
			if (++stalls > STALL_TRIES) {
				printf("HBOX UP queue stalled, modem reboots did not help: restarting ESP\n");
				esp_restart();
			}
			printf("HBOX UP queue stalled for %lld min: modem reboot %d\n",
			       (long long)((now_us - progress_us) / 60000000), stalls);
			modem_at("AT+CFUN=1,1", NULL, NULL, 5000);
			vTaskDelay(pdMS_TO_TICKS(15000));
			progress_us = esp_timer_get_time();
			ready = false;
			continue;
		}
		if (!upload) {
			/* архива на нашем сервере нет: час остаётся на карте (7 дней) и уходит только по запросу */
			store_sent(f);
			continue;
		}
		if (send_file(f, &info, TO_SERVER)) {
			store_sent(f);
			failures = 0;
		} else if (!ota.due) {
			set_state("wait");
			failures++;
			stats.errors++;
			vTaskDelay(pdMS_TO_TICKS(5000));
		}
	}
}

void uplink_start(struct settings *s)
{
	cfg = s;
	ota_init();
	xTaskCreatePinnedToCore(task, "uplink", 8192, NULL, 5, NULL, 0);

	/* таймер, а не проверка в задаче: сработает, даже если задача отправки зависла */
	static esp_timer_handle_t t;
	const esp_timer_create_args_t args = {.callback = watchdog, .name = "uplink_wd"};

	if (esp_timer_create(&args, &t) == ESP_OK) {
		esp_timer_start_periodic(t, 60 * 1000000LL);
	}
}
