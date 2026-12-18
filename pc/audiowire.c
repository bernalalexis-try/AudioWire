#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#include <shellapi.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <propsys.h>
#include <propidl.h>
#include <mmsystem.h>
#include <mmreg.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>
#include <opus/opus.h>
#include "sprites.h"

#define PUERTO 5005
#define OPUS_FRAMES 480 /* 10 ms a 48 kHz */
#define MAX_CLIENTES 16

static const GUID G_CLSID_Enum   = {0xBCDE0395,0xE52F,0x467C,{0x8E,0x3D,0xC4,0x57,0x92,0x91,0x69,0x2E}};
static const GUID G_IID_Enum     = {0xA95664D2,0x9614,0x4F35,{0xA7,0x46,0xDE,0x8D,0xB6,0x36,0x17,0xE6}};
static const GUID G_IID_Client   = {0x1CB9AD4C,0xDBFA,0x4C32,{0xB1,0x78,0xC2,0xF5,0x68,0xA7,0x03,0xB2}};
static const GUID G_IID_Capture  = {0xC8ADBD64,0xE71E,0x48A0,{0xA4,0xDE,0x18,0x5C,0x39,0x5C,0xD3,0x17}};
static const GUID G_SUB_FLOAT    = {0x00000003,0x0000,0x0010,{0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71}};
static const GUID G_SUB_PCM      = {0x00000001,0x0000,0x0010,{0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71}};
static const PROPERTYKEY G_PKEY_Nombre = {{0xA45C254E,0xDF1C,0x4EFD,{0x80,0x20,0x67,0xD1,0x46,0xA8,0x50,0xE0}},14};

static CRITICAL_SECTION cs;
/* id y nombre llegan en el saludo de las apps nuevas ("SWXH" + id + "\n" + nombre). */
/* ok: el usuario lo aceptó y recibe audio; mientras no, queda esperando.
   opus: la app avisó ("SWXO") que sabe decodificar Opus.
   reto: desafío al azar que un móvil emparejado tiene que firmar con su llave ("SWXC"/"SWXR");
   sinLlave: no supo firmarlo, así que se lo trata como uno nuevo. */
typedef struct {
    struct sockaddr_in dir; ULONGLONG visto; char id[17]; wchar_t nombre[48]; int ok, opus;
    unsigned char reto[16]; int hayReto, sinLlave;
} Cliente;
static Cliente clientes[MAX_CLIENTES];
static int nclientes = 0;
static SOCKET g_sock = INVALID_SOCKET;
static DWORD g_seq = 0;
static volatile LONG g_rate = 0, g_canales = 0;
static volatile ULONGLONG g_ultimoEnvio = 0;
static wchar_t g_disp[256] = L"Iniciando…";
static wchar_t g_errRed[128] = L"";
static volatile LONG g_vol = 100;
#define VOL_MAX 150
#define MAX_DATOS 1200
#define CADUCIDAD 3500

#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif

/* Móviles desactivados por IP (siguen conectados pero no reciben audio, solo durante
   esta sesión). Los bloqueados van por clave, más abajo. */
#define MAX_LISTA 32
static ULONG pausados[MAX_LISTA]; static int npausados = 0;
typedef struct { ULONG ip; wchar_t nombre[64]; } Nombre;
static Nombre nombres[MAX_LISTA]; static int nnombres = 0;

static int en_lista(const ULONG *l, int n, ULONG ip) {
    for (int i = 0; i < n; i++) if (l[i] == ip) return i;
    return -1;
}
static void agregar_a(ULONG *l, int *n, ULONG ip) { if (en_lista(l, *n, ip) < 0 && *n < MAX_LISTA) l[(*n)++] = ip; }
static void quitar_de(ULONG *l, int *n, ULONG ip) { int i = en_lista(l, *n, ip); if (i >= 0) l[i] = l[--*n]; }

static void ip_texto(ULONG ip, wchar_t *out) {
    const unsigned char *b = (const unsigned char *)&ip;
    swprintf(out, 16, L"%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
}

static const wchar_t *nombre_de(ULONG ip) {
    for (int i = 0; i < nnombres; i++) if (nombres[i].ip == ip) return nombres[i].nombre;
    return NULL;
}

/* El nombre de red del móvil (si el router lo conoce), sin frenar la red. */
static DWORD WINAPI hilo_nombre(LPVOID arg) {
    ULONG ip = (ULONG)(ULONG_PTR)arg;
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = ip;
    wchar_t n[64];
    if (GetNameInfoW((struct sockaddr *)&a, sizeof a, n, 64, NULL, 0, NI_NAMEREQD) != 0) return 0;
    wchar_t *punto = wcschr(n, L'.'); if (punto) *punto = 0;
    EnterCriticalSection(&cs);
    for (int i = 0; i < nnombres; i++)
        if (nombres[i].ip == ip) { wcsncpy(nombres[i].nombre, n, 63); nombres[i].nombre[63] = 0; break; }
    LeaveCriticalSection(&cs);
    return 0;
}

/* Nombres puestos desde el PC, por id del teléfono (o "ip:x.x.x.x" si la app no manda id).
   Se guardan en el registro como "clave<TAB>nombre". */
typedef struct { wchar_t clave[24]; wchar_t nombre[48]; } Alias;
static Alias alias[MAX_LISTA]; static int nalias = 0;

static void clave_de(const char *id, ULONG ip, wchar_t *out) {
    if (id && id[0]) swprintf(out, 24, L"%hs", id);
    else { wchar_t t[16]; ip_texto(ip, t); swprintf(out, 24, L"ip:%ls", t); }
}

static const wchar_t *alias_de(const wchar_t *clave) {
    for (int i = 0; i < nalias; i++) if (wcscmp(alias[i].clave, clave) == 0) return alias[i].nombre;
    return NULL;
}

static void alias_poner(const wchar_t *clave, const wchar_t *nombre) {
    int i = 0;
    while (i < nalias && wcscmp(alias[i].clave, clave)) i++;
    if (!nombre[0]) { if (i < nalias) alias[i] = alias[--nalias]; return; }
    if (i == nalias) { if (nalias == MAX_LISTA) return; nalias++; }
    wcsncpy(alias[i].clave, clave, 23); alias[i].clave[23] = 0;
    wcsncpy(alias[i].nombre, nombre, 47); alias[i].nombre[47] = 0;
}

static void alias_cargar(void) {
    wchar_t buf[MAX_LISTA * 80]; DWORD t = sizeof buf;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\AudioWire", L"Alias", RRF_RT_REG_MULTI_SZ, NULL, buf, &t) != ERROR_SUCCESS) return;
    for (wchar_t *p = buf; *p && nalias < MAX_LISTA;) {
        size_t largo = wcslen(p);
        wchar_t *tab = wcschr(p, L'\t');
        if (tab) { *tab = 0; alias_poner(p, tab + 1); }
        p += largo + 1;
    }
}

static void alias_guardar(void) {
    wchar_t buf[MAX_LISTA * 80]; size_t k = 0;
    EnterCriticalSection(&cs);
    for (int i = 0; i < nalias; i++) {
        k += swprintf(buf + k, 80, L"%ls\t%ls", alias[i].clave, alias[i].nombre);
        buf[k++] = 0;
    }
    int n = nalias;
    LeaveCriticalSection(&cs);
    buf[k++] = 0;
    if (n) RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\AudioWire", L"Alias", REG_MULTI_SZ, buf, (DWORD)(k * sizeof buf[0]));
    else RegDeleteKeyValueW(HKEY_CURRENT_USER, L"Software\\AudioWire", L"Alias");
}

/* Móviles bloqueados, por la misma clave que los alias: así un teléfono sigue bloqueado
   aunque el router le cambie la IP, y otro que reciba esa IP no queda bloqueado.
   Se guardan en el registro ("BloqueadosClaves"); la lista vieja por IP ("Bloqueados")
   se lee como claves "ip:x.x.x.x". */
static wchar_t bloqueados[MAX_LISTA][24]; static int nbloqueados = 0;

static int bloqueo_de(const wchar_t *clave) {
    for (int i = 0; i < nbloqueados; i++) if (wcscmp(bloqueados[i], clave) == 0) return i;
    return -1;
}
static void bloquear(const wchar_t *clave) {
    if (!clave[0] || bloqueo_de(clave) >= 0 || nbloqueados == MAX_LISTA) return;
    wcsncpy(bloqueados[nbloqueados], clave, 23); bloqueados[nbloqueados][23] = 0;
    nbloqueados++;
}
static void desbloquear_clave(const wchar_t *clave) {
    int i = bloqueo_de(clave);
    if (i >= 0 && i != --nbloqueados) wcscpy(bloqueados[i], bloqueados[nbloqueados]);
}

/* ¿Está bloqueado el móvil con esta clave e IP? Un bloqueo "ip:x.x.x.x" (app sin id o
   lista vieja) pasa al id del teléfono la primera vez que se lo ve; *cambio queda en 1
   si hay que guardar. Se llama dentro de cs. */
static int esta_bloqueado(const wchar_t *clave, ULONG ip, int *cambio) {
    if (bloqueo_de(clave) >= 0) return 1;
    wchar_t claveIp[24]; clave_de(NULL, ip, claveIp);
    int j = bloqueo_de(claveIp);
    if (j < 0) return 0;
    if (wcscmp(clave, claveIp)) {
        wcscpy(bloqueados[j], clave);
        const wchar_t *a = alias_de(claveIp);
        if (a && !alias_de(clave)) { wchar_t nom[48]; wcscpy(nom, a); alias_poner(clave, nom); }
        *cambio = 1;
    }
    return 1;
}

static void bloqueados_cargar(void) {
    wchar_t buf[MAX_LISTA * 26]; DWORD t = sizeof buf;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\AudioWire", L"BloqueadosClaves", RRF_RT_REG_MULTI_SZ, NULL, buf, &t) == ERROR_SUCCESS)
        for (wchar_t *p = buf; *p; p += wcslen(p) + 1) bloquear(p);
    ULONG ips[MAX_LISTA]; t = sizeof ips;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\AudioWire", L"Bloqueados", RRF_RT_REG_BINARY, NULL, ips, &t) == ERROR_SUCCESS)
        for (int i = 0; i < (int)(t / sizeof ips[0]); i++) { wchar_t c[24]; clave_de(NULL, ips[i], c); bloquear(c); }
}

static void bloqueados_guardar(void) {
    wchar_t buf[MAX_LISTA * 26]; size_t k = 0;
    EnterCriticalSection(&cs);
    for (int i = 0; i < nbloqueados; i++) {
        size_t l = wcslen(bloqueados[i]);
        memcpy(buf + k, bloqueados[i], (l + 1) * sizeof buf[0]);
        k += l + 1;
    }
    int n = nbloqueados;
    LeaveCriticalSection(&cs);
    buf[k++] = 0;
    if (n) RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\AudioWire", L"BloqueadosClaves", REG_MULTI_SZ, buf, (DWORD)(k * sizeof buf[0]));
    else RegDeleteKeyValueW(HKEY_CURRENT_USER, L"Software\\AudioWire", L"BloqueadosClaves");
    RegDeleteKeyValueW(HKEY_CURRENT_USER, L"Software\\AudioWire", L"Bloqueados");  /* ya pasada a claves */
}

/* Apps viejas (sin id): se aceptan solo durante esta sesión, por IP, porque no pueden
   emparejarse. Las nuevas quedan aceptadas por su llave, más abajo. */
static wchar_t permitidos[MAX_LISTA][24]; static int npermitidos = 0;
static wchar_t g_preguntando[24] = L"";
/* Si se cancela la ventana del código, no se vuelve a preguntar por ese móvil enseguida. */
static wchar_t g_pospuesto[24] = L""; static ULONGLONG g_pospuestoHasta = 0;
static HWND g_ventana = NULL;
#define WM_PEDIR (WM_APP + 3)
#define WM_VOLREMOTO (WM_APP + 4) /* un móvil cambió el volumen (wp = nuevo valor) */
#define WM_EMPAREJADO (WM_APP + 5) /* terminó el emparejamiento: se cierra la ventana del código */
#define TITULO_CODIGO L"AudioWire · código"

static int permitido(const wchar_t *clave) {
    for (int i = 0; i < npermitidos; i++) if (wcscmp(permitidos[i], clave) == 0) return 1;
    return 0;
}

/* Emparejamiento: la primera vez el PC muestra un código de 6 dígitos y el móvil, con ese
   código, le manda una llave al azar de 32 bytes ("SWXE"). Después, en cada conexión, el PC
   le manda un desafío y el móvil lo firma con la llave (HMAC-SHA256). Así no alcanza con
   copiar el id del saludo, que viaja sin protección. */
typedef struct { char id[17]; unsigned char sec[32]; } Llave;
static Llave llaves[MAX_LISTA]; static int nllaves = 0;
static unsigned char g_idPc[8]; /* para que el móvil sepa qué llave usar con este PC */
static struct { wchar_t clave[24]; char codigo[7]; unsigned char sal[16]; int activo, listo, intentos; } g_par;
#define MAX_INTENTOS 5

static void azar(void *p, ULONG n) {
    if (!BCRYPT_SUCCESS(BCryptGenRandom(NULL, (PUCHAR)p, n, BCRYPT_USE_SYSTEM_PREFERRED_RNG))) {
        /* No debería pasar; si pasa, no se usa un valor predecible. */
        MessageBoxW(NULL, L"No se pudieron generar números al azar.", L"AudioWire", MB_ICONERROR);
        ExitProcess(1);
    }
}

/* HMAC-SHA256. Devuelve 0 si falla, y entonces nadie queda aceptado. */
static int hmac(const void *k, ULONG nk, const void *m, ULONG nm, unsigned char out[32]) {
    BCRYPT_ALG_HANDLE alg; BCRYPT_HASH_HANDLE h; int ok = 0;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, BCRYPT_ALG_HANDLE_HMAC_FLAG))) return 0;
    if (BCRYPT_SUCCESS(BCryptCreateHash(alg, &h, NULL, 0, (PUCHAR)k, nk, 0))) {
        ok = BCRYPT_SUCCESS(BCryptHashData(h, (PUCHAR)m, nm, 0)) && BCRYPT_SUCCESS(BCryptFinishHash(h, out, 32, 0));
        BCryptDestroyHash(h);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

/* Compara sin cortar antes, para no dar pistas por el tiempo que tarda. */
static int iguales(const unsigned char *a, const unsigned char *b, int n) {
    unsigned char d = 0;
    for (int i = 0; i < n; i++) d |= a[i] ^ b[i];
    return d == 0;
}

/* Llave del emparejamiento: HMAC(código, "AWpar" + sal + id). */
static int clave_par(const char *codigo, const unsigned char sal[16], const char *id, unsigned char k[32]) {
    unsigned char m[5 + 16 + 16]; size_t li = strlen(id);
    memcpy(m, "AWpar", 5); memcpy(m + 5, sal, 16); memcpy(m + 21, id, li);
    return hmac(codigo, (ULONG)strlen(codigo), m, (ULONG)(21 + li), k);
}

/* "SWXE" + llave cifrada (llave XOR HMAC(k, "E")) + 16 bytes de HMAC(k, "M" + cifrada). */
static int abrir_par(const char *codigo, const unsigned char sal[16], const char *id, const unsigned char *p, unsigned char sec[32]) {
    unsigned char k[32], e[32], m[33], mac[32];
    if (!clave_par(codigo, sal, id, k)) return 0;
    m[0] = 'M'; memcpy(m + 1, p, 32);
    if (!hmac(k, 32, m, 33, mac) || !iguales(mac, p + 32, 16)) return 0;
    if (!hmac(k, 32, "E", 1, e)) return 0;
    for (int i = 0; i < 32; i++) sec[i] = p[i] ^ e[i];
    return 1;
}

/* "SWXR" + HMAC(llave, "AWres" + id del PC + desafío). */
static int respuesta_ok(const unsigned char sec[32], const unsigned char reto[16], const unsigned char *r) {
    unsigned char m[5 + 8 + 16], esp[32];
    memcpy(m, "AWres", 5); memcpy(m + 5, g_idPc, 8); memcpy(m + 13, reto, 16);
    return hmac(sec, 32, m, sizeof m, esp) && iguales(esp, r, 32);
}

static Llave *llave_de(const char *id) {
    for (int i = 0; i < nllaves; i++) if (strcmp(llaves[i].id, id) == 0) return &llaves[i];
    return NULL;
}

static void llave_poner(const char *id, const unsigned char sec[32]) {
    Llave *l = llave_de(id);
    if (!l) {
        if (nllaves == MAX_LISTA) memmove(llaves, llaves + 1, sizeof llaves[0] * --nllaves); /* se olvida la más vieja */
        l = &llaves[nllaves++];
        snprintf(l->id, sizeof l->id, "%s", id);
    }
    memcpy(l->sec, sec, 32);
}

static int nibble(wchar_t c) {
    return c >= L'0' && c <= L'9' ? c - L'0' : c >= L'a' && c <= L'f' ? c - L'a' + 10 : -1;
}

/* Se guardan en el registro como "id:llave en hex". */
static void llaves_cargar(void) {
    wchar_t buf[MAX_LISTA * 84]; DWORD t = sizeof buf;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\AudioWire", L"Llaves", RRF_RT_REG_MULTI_SZ, NULL, buf, &t) == ERROR_SUCCESS)
        for (wchar_t *p = buf; *p && nllaves < MAX_LISTA; p += wcslen(p) + 1) {
            wchar_t *dos = wcschr(p, L':');
            if (!dos || dos - p < 1 || dos - p > 16 || wcslen(dos + 1) != 64) continue;
            Llave *l = &llaves[nllaves]; int bien = 1;
            for (int i = 0; i < dos - p; i++) l->id[i] = (char)p[i];
            l->id[dos - p] = 0;
            for (int i = 0; i < 32 && bien; i++) {
                int a = nibble(dos[1 + 2 * i]), b = nibble(dos[2 + 2 * i]);
                if (a < 0 || b < 0) bien = 0; else l->sec[i] = (unsigned char)(a << 4 | b);
            }
            if (bien) nllaves++;
        }
    DWORD tid = sizeof g_idPc;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\AudioWire", L"IdPc", RRF_RT_REG_BINARY, NULL, g_idPc, &tid) != ERROR_SUCCESS
        || tid != sizeof g_idPc) {
        azar(g_idPc, sizeof g_idPc);
        RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\AudioWire", L"IdPc", REG_BINARY, g_idPc, sizeof g_idPc);
    }
}

static void llaves_guardar(void) {
    wchar_t buf[MAX_LISTA * 84]; size_t k = 0;
    EnterCriticalSection(&cs);
    for (int i = 0; i < nllaves; i++) {
        k += (size_t)swprintf(buf + k, 20, L"%hs:", llaves[i].id);
        for (int j = 0; j < 32; j++) k += (size_t)swprintf(buf + k, 3, L"%02x", llaves[i].sec[j]);
        buf[k++] = 0;
    }
    int n = nllaves;
    LeaveCriticalSection(&cs);
    buf[k++] = 0;
    if (n) RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\AudioWire", L"Llaves", REG_MULTI_SZ, buf, (DWORD)(k * sizeof buf[0]));
    else RegDeleteKeyValueW(HKEY_CURRENT_USER, L"Software\\AudioWire", L"Llaves");
    SecureZeroMemory(buf, sizeof buf);
}

/* id y nombre del saludo de una app nueva; una vieja manda solo "SWXH". */
static void leer_saludo(Cliente *c, const char *b, int n) {
    if (n <= 4) return;
    const char *p = b + 4, *nl = memchr(p, '\n', (size_t)(n - 4));
    if (!nl) return;
    int li = 0;
    for (const char *q = p; q < nl && li < 16; q++)
        if ((*q >= '0' && *q <= '9') || (*q >= 'a' && *q <= 'z') || (*q >= 'A' && *q <= 'Z')) c->id[li++] = *q;
    c->id[li] = 0;
    int w = MultiByteToWideChar(CP_UTF8, 0, nl + 1, (int)(b + n - nl - 1), c->nombre, 47);
    c->nombre[w > 0 ? w : 0] = 0;
}

static Cliente *cliente_de(ULONG ip) {
    for (int i = 0; i < nclientes; i++) if (clientes[i].dir.sin_addr.s_addr == ip) return &clientes[i];
    return NULL;
}

/* Cómo se muestra un móvil: el nombre puesto en el PC, el que manda el teléfono o el de la red.
   Vacío si no hay ninguno (se muestra solo la IP). Se llama dentro de cs. */
static void etiqueta(ULONG ip, wchar_t *out, int n) {
    const Cliente *c = cliente_de(ip);
    wchar_t clave[24]; clave_de(c ? c->id : NULL, ip, clave);
    const wchar_t *a = alias_de(clave), *r = nombre_de(ip);
    const wchar_t *t = a ? a : c && c->nombre[0] ? c->nombre : r ? r : L"";
    wcsncpy(out, t, n - 1); out[n - 1] = 0;
}

static void purgar(ULONGLONG ahora) {
    for (int i = 0; i < nclientes;) {
        if (ahora - clientes[i].visto > CADUCIDAD) clientes[i] = clientes[--nclientes];
        else i++;
    }
}

static int buscar(const struct sockaddr_in *d) {
    for (int i = 0; i < nclientes; i++)
        if (clientes[i].dir.sin_addr.s_addr == d->sin_addr.s_addr && clientes[i].dir.sin_port == d->sin_port) return i;
    return -1;
}

static int recibe(const Cliente *c) {
    return c->ok && en_lista(pausados, npausados, c->dir.sin_addr.s_addr) < 0;
}

/* Opus: los móviles que lo entienden reciben el audio comprimido (mucho menos Wi-Fi).
   Solo a 48 kHz; los demás siguen recibiendo PCM. Se llama dentro de cs. */
static OpusEncoder *g_enc = NULL;
static int g_encCanales = 0;
static short g_acum[OPUS_FRAMES * 2];
static int g_nacum = 0;
static DWORD g_seqOpus = 0;

/* Ajustes de compresión (menú "Compresión"): kbps (0 = automático: 128 estéreo / 64 mono),
   modo rápido (menos CPU, algo menos de calidad) y conexión inestable (Opus manda datos de
   respaldo para reconstruir paquetes perdidos, a cambio de algo de calidad). */
static volatile LONG g_opusKbps = 0, g_opusRapido = 0, g_opusFec = 0, g_opusCambio = 0;

static int usa_opus(const Cliente *c) { return c->opus && g_rate == 48000; }

static void enviar_opus(const short *pcm, int frames, int ch) {
    if (!g_enc || g_encCanales != ch || g_opusCambio) {
        if (g_enc) opus_encoder_destroy(g_enc);
        g_opusCambio = 0;
        int err = 0;
        g_enc = opus_encoder_create(48000, ch, OPUS_APPLICATION_RESTRICTED_LOWDELAY, &err);
        if (err != OPUS_OK) { g_enc = NULL; return; }
        int kbps = g_opusKbps ? (int)g_opusKbps : (ch == 2 ? 128 : 64);
        opus_encoder_ctl(g_enc, OPUS_SET_BITRATE(kbps * 1000));
        opus_encoder_ctl(g_enc, OPUS_SET_COMPLEXITY(g_opusRapido ? 3 : 10));
        opus_encoder_ctl(g_enc, OPUS_SET_INBAND_FEC(g_opusFec ? 1 : 0));
        opus_encoder_ctl(g_enc, OPUS_SET_PACKET_LOSS_PERC(g_opusFec ? 10 : 0));
        g_encCanales = ch;
        g_nacum = 0;
    }
    char paq[12 + 1500];
    DWORD rate = 48000;
    paq[0] = 'S'; paq[1] = 'W'; paq[2] = 'O'; paq[3] = (char)ch;
    memcpy(paq + 4, &rate, 4);
    for (int off = 0; off < frames;) {
        int f = OPUS_FRAMES - g_nacum;
        if (f > frames - off) f = frames - off;
        memcpy(g_acum + (size_t)g_nacum * ch, pcm + (size_t)off * ch, (size_t)f * ch * sizeof(short));
        g_nacum += f; off += f;
        if (g_nacum < OPUS_FRAMES) break;
        g_nacum = 0;
        int n = opus_encode(g_enc, g_acum, OPUS_FRAMES, (unsigned char *)paq + 12, 1500);
        if (n <= 0) continue;
        DWORD seq = g_seqOpus++;
        memcpy(paq + 8, &seq, 4);
        for (int i = 0; i < nclientes; i++)
            if (recibe(&clientes[i]) && usa_opus(&clientes[i]))
                sendto(g_sock, paq, 12 + n, 0, (struct sockaddr *)&clientes[i].dir, sizeof clientes[i].dir);
    }
}

static void enviar(const short *pcm, int frames, int conSonido) {
    EnterCriticalSection(&cs);
    ULONGLONG ahora = GetTickCount64();
    purgar(ahora);
    int conPcm = 0, conOpus = 0;
    for (int i = 0; i < nclientes; i++)
        if (recibe(&clientes[i])) { if (usa_opus(&clientes[i])) conOpus++; else conPcm++; }
    if ((conPcm || conOpus) && g_sock != INVALID_SOCKET) {
        if (conSonido) g_ultimoEnvio = ahora;
        int ch = (int)g_canales, maxF = MAX_DATOS / (ch * 2);
        if (conOpus) enviar_opus(pcm, frames, ch); else g_nacum = 0;
        DWORD rate = (DWORD)g_rate;
        char paq[12 + MAX_DATOS];
        paq[0] = 'S'; paq[1] = 'W'; paq[2] = 'A'; paq[3] = (char)ch;
        memcpy(paq + 4, &rate, 4);
        for (int off = 0; conPcm && off < frames; off += maxF) {
            int f = frames - off < maxF ? frames - off : maxF;
            DWORD seq = g_seq++;
            memcpy(paq + 8, &seq, 4);
            memcpy(paq + 12, pcm + (size_t)off * ch, (size_t)f * ch * 2);
            for (int i = 0; i < nclientes; i++)
                if (recibe(&clientes[i]) && !usa_opus(&clientes[i]))
                    sendto(g_sock, paq, 12 + f * ch * 2, 0, (struct sockaddr *)&clientes[i].dir, sizeof clientes[i].dir);
        }
    }
    LeaveCriticalSection(&cs);
}

static DWORD WINAPI hilo_red(LPVOID arg) {
    (void)arg;
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    BOOL excl = TRUE;
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (char *)&excl, sizeof excl);
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons(PUERTO);
    a.sin_addr.s_addr = INADDR_ANY;
    /* Si no se puede abrir la red se avisa el motivo real: "ocupado" solo si otro programa
       ya usa el puerto. */
    if (s == INVALID_SOCKET || bind(s, (struct sockaddr *)&a, sizeof a)) {
        int err = WSAGetLastError();
        if (s != INVALID_SOCKET) closesocket(s);
        EnterCriticalSection(&cs);
        if (err == WSAEADDRINUSE || err == WSAEACCES) swprintf(g_errRed, 128, L"Puerto %d ocupado", PUERTO);
        else swprintf(g_errRed, 128, L"Red no disponible (error %d)", err);
        LeaveCriticalSection(&cs);
        return 0;
    }
    BOOL no = FALSE; DWORD ret = 0;
    WSAIoctl(s, SIO_UDP_CONNRESET, &no, sizeof no, NULL, 0, &ret, NULL, NULL);
    int tam = 256 * 1024;
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, (char *)&tam, sizeof tam);
    g_sock = s;

    for (;;) {
        char b[64];
        struct sockaddr_in de; int l = sizeof de;
        int n = recvfrom(s, b, sizeof b, 0, (struct sockaddr *)&de, &l);
        if (n < 4 || b[0] != 'S' || b[1] != 'W' || b[2] != 'X') { if (n < 0) Sleep(10); continue; }
        EnterCriticalSection(&cs);
        ULONGLONG ahora = GetTickCount64();
        ULONG ip = de.sin_addr.s_addr;
        int i = buscar(&de), guardar = 0, bloqueado = 0, guardarLlaves = 0;
        if (b[3] == 'H') {
            /* Se mira el id del saludo, no la IP: el router puede cambiarla. */
            Cliente sal = {0}; leer_saludo(&sal, b, n);
            wchar_t clave[24]; clave_de(sal.id, ip, clave);
            bloqueado = esta_bloqueado(clave, ip, &guardar);
            if (bloqueado && i >= 0) { clientes[i] = clientes[--nclientes]; i = -1; }
        }
        if (b[3] == 'H' && !bloqueado) {
            Cliente *c = NULL;
            if (i >= 0) { c = &clientes[i]; c->visto = ahora; leer_saludo(c, b, n); }
            else if (nclientes < MAX_CLIENTES) {
                c = &clientes[nclientes++];
                memset(c, 0, sizeof *c);
                c->dir = de; c->visto = ahora;
                leer_saludo(c, b, n);
                if (!nombre_de(ip) && nnombres < MAX_LISTA) {
                    nombres[nnombres].ip = ip; nombres[nnombres].nombre[0] = 0; nnombres++;
                    HANDLE t = CreateThread(NULL, 0, hilo_nombre, (LPVOID)(ULONG_PTR)ip, 0, NULL);
                    if (t) CloseHandle(t);
                }
            }
            /* "SWXP" + volumen: aceptado (un móvil viejo solo mira los 4 primeros bytes).
               "SWXW": esperando que lo acepten en el PC.
               "SWXC" + id del PC + desafío: emparejado, tiene que firmarlo.
               "SWXK" + id del PC + sal: aceptado, falta que escriban el código en el móvil. */
            unsigned char r[4 + 8 + 16] = {'S', 'W', 'X', 'W'}; int nr = 4;
            if (c) {
                wchar_t clave[24]; clave_de(c->id, ip, clave);
                Llave *ll = c->id[0] ? llave_de(c->id) : NULL;
                if (!c->ok && !c->id[0]) c->ok = permitido(clave);
                if (c->ok) { r[3] = 'P'; r[4] = (unsigned char)g_vol; nr = 5; }
                else if (ll && !c->sinLlave) {
                    if (!c->hayReto) { azar(c->reto, 16); c->hayReto = 1; }
                    r[3] = 'C'; memcpy(r + 4, g_idPc, 8); memcpy(r + 12, c->reto, 16); nr = 28;
                } else if (g_par.activo && wcscmp(g_par.clave, clave) == 0) {
                    r[3] = 'K'; memcpy(r + 4, g_idPc, 8); memcpy(r + 12, g_par.sal, 16); nr = 28;
                } else if (!g_preguntando[0] && g_ventana
                           && !(wcscmp(g_pospuesto, clave) == 0 && ahora < g_pospuestoHasta)) {
                    /* Se pregunta por un móvil a la vez; los demás esperan su turno. */
                    wcscpy(g_preguntando, clave);
                    PostMessageW(g_ventana, WM_PEDIR, 0, (LPARAM)ip);
                }
            }
            sendto(s, (const char *)r, nr, 0, (struct sockaddr *)&de, sizeof de);
        } else if (b[3] == 'R' && n >= 36 && i >= 0 && clientes[i].hayReto && !clientes[i].ok) {
            /* Respuesta al desafío: si la firma está bien, recibe audio; si no, se lo trata
               como un móvil nuevo (se pregunta y se empareja de nuevo). */
            Cliente *c = &clientes[i];
            Llave *ll = llave_de(c->id);
            c->hayReto = 0;
            if (ll && respuesta_ok(ll->sec, c->reto, (const unsigned char *)b + 4)) {
                c->ok = 1;
                char r[5] = {'S', 'W', 'X', 'P', (char)g_vol};
                sendto(s, r, 5, 0, (struct sockaddr *)&de, sizeof de);
            } else c->sinLlave = 1;
        } else if (b[3] == 'N' && i >= 0 && !clientes[i].ok) {
            clientes[i].sinLlave = 1; /* el móvil perdió su llave para este PC */
        } else if (b[3] == 'E' && n >= 52 && i >= 0 && g_par.activo && clientes[i].id[0]) {
            /* El móvil escribió el código: trae su llave cifrada con él. */
            Cliente *c = &clientes[i];
            wchar_t clave[24]; clave_de(c->id, ip, clave);
            if (wcscmp(clave, g_par.clave) == 0) {
                unsigned char sec[32];
                if (abrir_par(g_par.codigo, g_par.sal, c->id, (const unsigned char *)b + 4, sec)) {
                    llave_poner(c->id, sec);
                    SecureZeroMemory(sec, sizeof sec);
                    c->ok = 1; c->sinLlave = 0; c->hayReto = 0;
                    g_par.activo = 0; g_par.listo = 1; guardarLlaves = 1;
                    char r[5] = {'S', 'W', 'X', 'P', (char)g_vol};
                    sendto(s, r, 5, 0, (struct sockaddr *)&de, sizeof de);
                } else {
                    /* Código equivocado: pocos intentos, para que no se pueda adivinar probando. */
                    sendto(s, "SWXF", 4, 0, (struct sockaddr *)&de, sizeof de);
                    if (++g_par.intentos >= MAX_INTENTOS) g_par.activo = 0;
                }
                if (!g_par.activo && g_ventana) PostMessageW(g_ventana, WM_EMPAREJADO, 0, 0);
            }
        } else if (b[3] == 'V' && n >= 5 && i >= 0 && clientes[i].ok) {
            /* "SWXV" + volumen pedido desde el móvil (0..VOL_MAX). */
            int v = (unsigned char)b[4];
            if (v > VOL_MAX) v = VOL_MAX;
            g_vol = v;
            if (g_ventana) PostMessageW(g_ventana, WM_VOLREMOTO, (WPARAM)v, 0);
            char r[5] = {'S', 'W', 'X', 'P', (char)v};
            sendto(s, r, 5, 0, (struct sockaddr *)&de, sizeof de);
        } else if (b[3] == 'O' && i >= 0) clientes[i].opus = 1;
        else if (b[3] == 'B' && i >= 0) clientes[i] = clientes[--nclientes];
        LeaveCriticalSection(&cs);
        if (guardar) { bloqueados_guardar(); alias_guardar(); }
        if (guardarLlaves) llaves_guardar();
        /* La búsqueda se contesta a todos: el bloqueo se aplica al saludo, por id. */
        if (b[3] == 'D') {
            char r[80] = "SWXI";
            wchar_t nombre[MAX_COMPUTERNAME_LENGTH + 1]; DWORD tn = MAX_COMPUTERNAME_LENGTH + 1;
            if (!GetComputerNameW(nombre, &tn)) wcscpy(nombre, L"PC");
            int nb = WideCharToMultiByte(CP_UTF8, 0, nombre, -1, r + 4, sizeof r - 5, NULL, NULL);
            sendto(s, r, nb > 0 ? 4 + nb - 1 : 4, 0, (struct sockaddr *)&de, sizeof de);
        }
    }
}

static void ip_local(wchar_t *out, int n) {
    wcscpy(out, L"Sin red");
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET; a.sin_port = htons(1);
    a.sin_addr.s_addr = inet_addr("10.255.255.255");
    if (connect(s, (struct sockaddr *)&a, sizeof a) == 0) {
        struct sockaddr_in yo; int len = sizeof yo;
        if (getsockname(s, (struct sockaddr *)&yo, &len) == 0) {
            unsigned char *b = (unsigned char *)&yo.sin_addr;
            swprintf(out, n, L"%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
        }
    }
    closesocket(s);
}

static int tipo_formato(WAVEFORMATEX *w) {
    if (w->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) return 1;
    if (w->wFormatTag == WAVE_FORMAT_PCM) return 2;
    if (w->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        WAVEFORMATEXTENSIBLE *e = (WAVEFORMATEXTENSIBLE *)w;
        if (IsEqualGUID(&e->SubFormat, &G_SUB_FLOAT)) return 1;
        if (IsEqualGUID(&e->SubFormat, &G_SUB_PCM)) return 2;
    }
    return 0;
}

static void convertir(const BYTE *in, short *out, UINT32 muestras, int tipo, int bytes) {
    float g = g_vol / 100.0f;
    for (UINT32 i = 0; i < muestras; i++, in += bytes) {
        float f;
        if (tipo == 1) f = *(const float *)in * 32767.0f;
        else if (bytes == 2) f = *(const short *)in;
        else if (bytes == 3) f = (short)(in[1] | (in[2] << 8));
        else f = (float)(*(const int *)in >> 16);
        f *= g;
        out[i] = (short)(f > 32767.f ? 32767 : f < -32768.f ? -32768 : (int)f);
    }
}

static void poner_disp(const wchar_t *t) {
    EnterCriticalSection(&cs);
    wcsncpy(g_disp, t, 255); g_disp[255] = 0;
    LeaveCriticalSection(&cs);
}

static DWORD WINAPI hilo_captura(LPVOID arg) {
    (void)arg;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    for (;;) {
        IMMDeviceEnumerator *en = NULL; IMMDevice *dev = NULL; IAudioClient *ac = NULL;
        IAudioCaptureClient *cc = NULL; WAVEFORMATEX *wfx = NULL; LPWSTR id = NULL;
        short *buf = NULL; const wchar_t *err = NULL; HRESULT hr;

        if (FAILED(CoCreateInstance(&G_CLSID_Enum, NULL, CLSCTX_ALL, &G_IID_Enum, (void **)&en))) { err = L"No se pudo iniciar el audio"; goto fin; }
        if (FAILED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eRender, eConsole, &dev))) { err = L"No hay dispositivo de salida"; goto fin; }
        IMMDevice_GetId(dev, &id);

        IPropertyStore *ps = NULL;
        if (SUCCEEDED(IMMDevice_OpenPropertyStore(dev, STGM_READ, &ps))) {
            PROPVARIANT pv; PropVariantInit(&pv);
            if (SUCCEEDED(IPropertyStore_GetValue(ps, &G_PKEY_Nombre, &pv)) && pv.vt == VT_LPWSTR) poner_disp(pv.pwszVal);
            PropVariantClear(&pv);
            IPropertyStore_Release(ps);
        }

        if (FAILED(IMMDevice_Activate(dev, &G_IID_Client, CLSCTX_ALL, NULL, (void **)&ac))) { err = L"No se pudo abrir el dispositivo"; goto fin; }
        if (FAILED(IAudioClient_GetMixFormat(ac, &wfx))) { err = L"Formato de audio desconocido"; goto fin; }
        int tipo = tipo_formato(wfx), bytes = wfx->wBitsPerSample / 8;
        if (!tipo || (tipo == 1 && bytes != 4) || (tipo == 2 && (bytes < 2 || bytes > 4))) { err = L"Formato de audio no soportado"; goto fin; }

        hr = IAudioClient_Initialize(ac, AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, 200000, 0, wfx, NULL);
        if (FAILED(hr)) { err = L"No se pudo iniciar la captura"; goto fin; }
        UINT32 tamBuf = 0;
        IAudioClient_GetBufferSize(ac, &tamBuf);
        if (FAILED(IAudioClient_GetService(ac, &G_IID_Capture, (void **)&cc))) { err = L"No se pudo iniciar la captura"; goto fin; }

        int canales = wfx->nChannels, salida = canales > 2 ? 2 : canales;
        buf = (short *)malloc((size_t)tamBuf * canales * sizeof(short));
        if (!buf) { err = L"No hay memoria para la captura"; goto fin; }
        EnterCriticalSection(&cs);
        g_rate = (LONG)wfx->nSamplesPerSec; g_canales = salida;
        LeaveCriticalSection(&cs);

        IAudioClient_Start(ac);
        for (int vuelta = 1;; vuelta++) {
            Sleep(10);
            UINT32 paquete = 0;
            hr = IAudioCaptureClient_GetNextPacketSize(cc, &paquete);
            if (FAILED(hr)) break;
            while (paquete) {
                BYTE *datos; UINT32 frames; DWORD flags;
                if (FAILED(IAudioCaptureClient_GetBuffer(cc, &datos, &frames, &flags, NULL, NULL))) { paquete = 0; break; }
                int silencio = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
                /* ReleaseBuffer tiene que recibir los mismos frames que dio GetBuffer (o 0):
                   si se recortan para que entren en buf, se libera igual el paquete entero. */
                UINT32 recibidos = frames;
                if (frames > tamBuf) frames = tamBuf;
                if (silencio) memset(buf, 0, (size_t)frames * canales * sizeof(short));
                else convertir(datos, buf, frames * canales, tipo, bytes);
                IAudioCaptureClient_ReleaseBuffer(cc, recibidos);
                if (canales > 2)
                    for (UINT32 f = 0; f < frames; f++) {
                        buf[f * 2] = buf[f * canales];
                        buf[f * 2 + 1] = buf[f * canales + 1];
                    }
                enviar(buf, (int)frames, !silencio);
                if (FAILED(IAudioCaptureClient_GetNextPacketSize(cc, &paquete))) break;
            }

            if (vuelta % 200 == 0) {
                IMMDevice *d2 = NULL; LPWSTR id2 = NULL; int cambio = 0;
                if (SUCCEEDED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eRender, eConsole, &d2))) {
                    if (SUCCEEDED(IMMDevice_GetId(d2, &id2))) { cambio = !id || wcscmp(id, id2) != 0; CoTaskMemFree(id2); }
                    IMMDevice_Release(d2);
                }
                if (cambio) break;
            }
        }
        IAudioClient_Stop(ac);
    fin:
        if (err) { poner_disp(err); Sleep(1000); }
        free(buf);
        if (cc) IAudioCaptureClient_Release(cc);
        if (wfx) CoTaskMemFree(wfx);
        if (ac) IAudioClient_Release(ac);
        if (id) CoTaskMemFree(id);
        if (dev) IMMDevice_Release(dev);
        if (en) IMMDeviceEnumerator_Release(en);
        Sleep(200);
    }
    return 0;
}

#define COL_FONDO  RGB(250, 247, 242)
#define COL_TEXTO  RGB(43, 38, 34)
#define COL_SUAVE  RGB(154, 145, 138)
#define COL_ACENTO RGB(240, 101, 30)
#define COL_ERROR  RGB(192, 57, 43)
#define T_ANIM 1
#define T_ESTADO 2

static int dpi = 96;
static int S(int v) { return MulDiv(v, dpi, 96); }

static HBITMAP fotogramas[2][SPR_N];
static int sprW, sprH;
static int modo = 0, cuadro = 0;
static HFONT fIP, fEstado, fDisp;
static HBRUSH brFondo;
static HDC memDC; static HBITMAP memBmp; static HGDIOBJ memViejo;
static wchar_t txtIP[32] = L"", txtEstado[96] = L"", txtDisp[300] = L"";
static COLORREF colEstado = COL_SUAVE;
static ULONGLONG tIP = 0;
static int arrastrando = 0;

#define WM_BANDEJA (WM_APP + 1)
#define WM_MOSTRAR (WM_APP + 2)
#define CMD_ABRIR 1
#define CMD_SILENCIAR 2
#define CMD_SALIR 3
#define CMD_DISP 100     /* + móvil * 3 + acción (0 activar/desactivar, 1 renombrar, 2 bloquear) */
#define CMD_DESBLOQ 200  /* + posición en la lista de bloqueados */
#define CMD_KBPS 300     /* + posición en KBPS_OPC */
#define CMD_RAPIDO 320
#define CMD_FEC 321

static const LONG KBPS_OPC[] = {0, 64, 96, 128, 192, 256};
#define N_KBPS (int)(sizeof KBPS_OPC / sizeof KBPS_OPC[0])

static LONG reg_dword(const wchar_t *nombre, LONG def, LONG max) {
    DWORD v, t = sizeof v;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\AudioWire", nombre, RRF_RT_REG_DWORD, NULL, &v, &t) == ERROR_SUCCESS && v <= (DWORD)max)
        return (LONG)v;
    return def;
}
static void comp_cargar(void) {
    g_opusKbps = reg_dword(L"OpusKbps", 0, 510);
    g_opusRapido = reg_dword(L"OpusRapido", 0, 1);
    g_opusFec = reg_dword(L"OpusFec", 0, 1);
}
static void comp_guardar(void) {
    DWORD v = (DWORD)g_opusKbps;
    RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\AudioWire", L"OpusKbps", REG_DWORD, &v, sizeof v);
    v = (DWORD)g_opusRapido;
    RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\AudioWire", L"OpusRapido", REG_DWORD, &v, sizeof v);
    v = (DWORD)g_opusFec;
    RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\AudioWire", L"OpusFec", REG_DWORD, &v, sizeof v);
    g_opusCambio = 1; /* el encoder se rehace con el próximo audio */
}
static void menu_compresion(HMENU sub) {
    for (int i = 0; i < N_KBPS; i++) {
        wchar_t t[48];
        if (KBPS_OPC[i]) swprintf(t, 48, L"%ld kbps", (long)KBPS_OPC[i]);
        else wcscpy(t, L"Automático");
        AppendMenuW(sub, MF_STRING | (g_opusKbps == KBPS_OPC[i] ? MF_CHECKED : 0), CMD_KBPS + i, t);
    }
    AppendMenuW(sub, MF_SEPARATOR, 0, NULL);
    AppendMenuW(sub, MF_STRING | (g_opusRapido ? MF_CHECKED : 0), CMD_RAPIDO, L"Modo rápido (menos CPU)");
    AppendMenuW(sub, MF_STRING | (g_opusFec ? MF_CHECKED : 0), CMD_FEC, L"Conexión inestable (repara cortes)");
}
static ULONG menuIPs[MAX_CLIENTES];
static wchar_t menuBloq[MAX_LISTA][24];
static int nmenuIPs = 0, nmenuBloq = 0, estadoClic = 0;
static NOTIFYICONDATAW nid;
static UINT WM_TASKBAR_CREADA;
static int enBandeja = 0, iconoActivo = -1;
static HICON icoIdle, icoActivo;
static wchar_t tipActual[128] = L"";
static LONG volPrevio = 100;

static void vol_cargar(void) {
    DWORD v, t = sizeof v;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\AudioWire", L"Volumen", RRF_RT_REG_DWORD, NULL, &v, &t) == ERROR_SUCCESS && v <= VOL_MAX)
        g_vol = (LONG)v;
}
static void vol_guardar(void) {
    DWORD v = (DWORD)g_vol;
    RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\AudioWire", L"Volumen", REG_DWORD, &v, sizeof v);
}

static int y_base(void) { return S(18) + sprH + S(8); }
static int vol_y(void) { return y_base() + S(112); }
static int vol_izq(void) { return S(54); }
static int vol_der(int ancho) { return ancho - S(66); }

static void circulo(HDC dc, float cx, float cy, float r, COLORREF col) {
    int x0 = (int)floorf(cx - r) - 1, y0 = (int)floorf(cy - r) - 1, n = (int)ceilf(2 * r) + 3;
    BITMAPINFO bi = {0};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = n; bi.bmiHeader.biHeight = -n;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
    unsigned int *px;
    HBITMAP b = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, (void **)&px, NULL, 0);
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++) {
            int c = 0;
            for (int sy = 0; sy < 4; sy++)
                for (int sx = 0; sx < 4; sx++) {
                    float dx = x0 + x + (sx + .5f) / 4 - cx, dy = y0 + y + (sy + .5f) / 4 - cy;
                    c += dx * dx + dy * dy <= r * r;
                }
            unsigned a = c * 255 / 16;
            px[y * n + x] = (a << 24) | ((GetRValue(col) * a / 255) << 16) | ((GetGValue(col) * a / 255) << 8) | (GetBValue(col) * a / 255);
        }
    HDC m = CreateCompatibleDC(dc);
    HGDIOBJ v = SelectObject(m, b);
    BLENDFUNCTION bf = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    AlphaBlend(dc, x0, y0, n, n, m, 0, 0, n, n, bf);
    SelectObject(m, v); DeleteDC(m); DeleteObject(b);
}

static void altavoz(HDC dc, int cx, int cy, int t, int ondas, COLORREF col) {
    const int K = 4, n = t * K;
    BITMAPINFO bi = {0};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = n; bi.bmiHeader.biHeight = -n;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
    unsigned int *big, *px;
    HBITMAP bb = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, (void **)&big, NULL, 0);
    HDC m = CreateCompatibleDC(dc);
    HGDIOBJ v = SelectObject(m, bb);
    HBRUSH blanco = (HBRUSH)GetStockObject(WHITE_BRUSH);
    HPEN sinBorde = (HPEN)GetStockObject(NULL_PEN);
    SelectObject(m, blanco); SelectObject(m, sinBorde);
    float u = n / 24.0f;
    POINT cuerpo[6] = {{(int)(3*u),(int)(9*u)},{(int)(7*u),(int)(9*u)},{(int)(12*u),(int)(4.5f*u)},
                       {(int)(12*u),(int)(19.5f*u)},{(int)(7*u),(int)(15*u)},{(int)(3*u),(int)(15*u)}};
    Polygon(m, cuerpo, 6);
    HPEN p = CreatePen(PS_SOLID, (int)(2.2f*u), RGB(255, 255, 255));
    SelectObject(m, p); SelectObject(m, GetStockObject(NULL_BRUSH));
    int c = (int)(12*u), my = n / 2;
    if (ondas == 0) {
        MoveToEx(m, (int)(15.5f*u), (int)(9*u), NULL); LineTo(m, (int)(21.5f*u), (int)(15*u));
        MoveToEx(m, (int)(21.5f*u), (int)(9*u), NULL); LineTo(m, (int)(15.5f*u), (int)(15*u));
    }
    for (int w = 1; w <= ondas; w++) {
        int r = (int)((w == 1 ? 4.5f : 8.5f) * u);
        Arc(m, c - r, my - r, c + r, my + r, c + r, my + r * 3 / 4, c + r, my - r * 3 / 4);
    }
    SelectObject(m, v); DeleteDC(m); DeleteObject(p);

    bi.bmiHeader.biWidth = t; bi.bmiHeader.biHeight = -t;
    HBITMAP sb = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, (void **)&px, NULL, 0);
    for (int y = 0; y < t; y++)
        for (int x = 0; x < t; x++) {
            unsigned sum = 0;
            for (int sy = 0; sy < K; sy++)
                for (int sx = 0; sx < K; sx++) sum += big[(y * K + sy) * n + x * K + sx] & 0xFF;
            unsigned a = sum / (K * K);
            px[y * t + x] = (a << 24) | ((GetRValue(col) * a / 255) << 16) | ((GetGValue(col) * a / 255) << 8) | (GetBValue(col) * a / 255);
        }
    DeleteObject(bb);
    m = CreateCompatibleDC(dc);
    v = SelectObject(m, sb);
    BLENDFUNCTION bf = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    AlphaBlend(dc, cx - t / 2, cy - t / 2, t, t, m, 0, 0, t, t, bf);
    SelectObject(m, v); DeleteDC(m); DeleteObject(sb);
}

static void barra(HDC dc, int x1, int x2, int y, int grosor, COLORREF col) {
    if (x2 <= x1) return;
    HBRUSH br = CreateSolidBrush(col);
    RECT r = {x1, y - grosor / 2, x2, y - grosor / 2 + grosor};
    FillRect(dc, &r, br);
    DeleteObject(br);
    circulo(dc, x1, y - grosor / 2 + grosor / 2.0f, grosor / 2.0f, col);
    circulo(dc, x2, y - grosor / 2 + grosor / 2.0f, grosor / 2.0f, col);
}

static void pintar_volumen(HDC dc, int ancho) {
    int y = vol_y(), x1 = vol_izq(), x2 = vol_der(ancho);
    int xv = x1 + (x2 - x1) * g_vol / VOL_MAX;
    int x100 = x1 + (x2 - x1) * 100 / VOL_MAX;

    altavoz(dc, x1 - S(22), y, S(22), g_vol == 0 ? 0 : g_vol < 50 ? 1 : 2, g_vol ? COL_TEXTO : COL_SUAVE);

    barra(dc, x1, x2, y, S(4), RGB(229, 221, 210));
    HBRUSH bm = CreateSolidBrush(RGB(205, 196, 186));
    RECT rm = {x100 - S(1) / 2, y - S(7), x100 - S(1) / 2 + (S(1) < 1 ? 1 : S(1)), y - S(4)};
    FillRect(dc, &rm, bm); DeleteObject(bm);
    barra(dc, x1, xv, y, S(4), g_vol > 100 ? RGB(214, 69, 20) : COL_ACENTO);

    float r = (float)S(arrastrando ? 9 : 8);
    circulo(dc, xv, y + .5f, r + 1, RGB(236, 228, 218));
    circulo(dc, xv, y, r, g_vol > 100 ? RGB(214, 69, 20) : COL_ACENTO);
    circulo(dc, xv, y, r - S(3), RGB(255, 255, 255));

    wchar_t t[8]; swprintf(t, 8, L"%ld %%", (long)g_vol);
    RECT rt = {x2 + S(14), y - S(12), ancho - S(14), y + S(12)};
    SelectObject(dc, fEstado);
    SetTextColor(dc, COL_TEXTO);
    DrawTextW(dc, t, -1, &rt, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
}

static int en_icono(int x, int y) {
    int cx = vol_izq() - S(22), cy = vol_y();
    return x >= cx - S(14) && x <= cx + S(14) && y >= cy - S(14) && y <= cy + S(14);
}

/* La línea de estado abre la lista de dispositivos cuando hay alguno. */
static int en_estado(HWND h, int x, int y) {
    RECT rc; GetClientRect(h, &rc);
    int ey = y_base() + S(46);
    return estadoClic && x >= S(16) && x <= rc.right - S(16) && y >= ey && y <= ey + S(24);
}

static int en_volumen(HWND h, int x, int y) {
    RECT rc; GetClientRect(h, &rc);
    int vy = vol_y();
    return x >= vol_izq() - S(12) && x <= vol_der(rc.right) + S(12) && y >= vy - S(16) && y <= vy + S(16);
}

static void vol_desde_x(HWND h, int x) {
    RECT rc; GetClientRect(h, &rc);
    int x1 = vol_izq(), x2 = vol_der(rc.right);
    int v = (int)lround((double)(x - x1) * VOL_MAX / (x2 - x1));
    if (v > 95 && v < 105) v = 100;
    v = v < 0 ? 0 : v > VOL_MAX ? VOL_MAX : v;
    if (v != g_vol) { g_vol = v; InvalidateRect(h, NULL, FALSE); }
}

static void vol_sumar(HWND h, int d) {
    int v = g_vol + d;
    v = v < 0 ? 0 : v > VOL_MAX ? VOL_MAX : v;
    if (v != g_vol) { g_vol = v; vol_guardar(); InvalidateRect(h, NULL, FALSE); }
}

static void bandeja_actualizar(int sonando) {
    if (!enBandeja) return;
    wchar_t tip[128];
    wchar_t e[96]; wcscpy(e, wcsncmp(txtEstado, L"●  ", 3) == 0 ? txtEstado + 3 : txtEstado);
    wchar_t *flecha = wcsstr(e, L"  ▾"); if (flecha) *flecha = 0;
    swprintf(tip, 128, L"AudioWire · %ls\n%ls", e, txtIP);
    if (sonando != iconoActivo || wcscmp(tip, tipActual)) {
        iconoActivo = sonando;
        wcscpy(tipActual, tip);
        nid.hIcon = sonando ? icoActivo : icoIdle;
        wcsncpy(nid.szTip, tip, 127); nid.szTip[127] = 0;
        nid.uFlags = NIF_ICON | NIF_TIP;
        Shell_NotifyIconW(NIM_MODIFY, &nid);
    }
}

static void a_bandeja(HWND h) {
    memset(&nid, 0, sizeof nid);
    nid.cbSize = sizeof nid;
    nid.hWnd = h;
    nid.uID = 1;
    nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid.uCallbackMessage = WM_BANDEJA;
    nid.hIcon = modo ? icoActivo : icoIdle;
    wcscpy(nid.szTip, L"AudioWire");
    Shell_NotifyIconW(NIM_ADD, &nid);
    enBandeja = 1; iconoActivo = -1; tipActual[0] = 0;
    ShowWindow(h, SW_HIDE);
    bandeja_actualizar(modo);
}

static void restaurar(HWND h) {
    if (enBandeja) { Shell_NotifyIconW(NIM_DELETE, &nid); enBandeja = 0; }
    ShowWindow(h, SW_RESTORE);
    SetForegroundWindow(h);
}

/* Un submenú por móvil conectado y, si hay, la lista de bloqueados para desbloquearlos. */
static void menu_dispositivos(HMENU m) {
    EnterCriticalSection(&cs);
    purgar(GetTickCount64());
    int n = 0;
    for (int i = 0; i < nclientes; i++) {
        ULONG ip = clientes[i].dir.sin_addr.s_addr;
        if (!clientes[i].ok || en_lista(menuIPs, n, ip) >= 0) continue;
        menuIPs[n] = ip;
        wchar_t ipt[16], nom[48], t[128];
        ip_texto(ip, ipt);
        etiqueta(ip, nom, 48);
        int pausa = en_lista(pausados, npausados, ip) >= 0;
        const wchar_t *marca = pausa ? L"  ·  desactivado" : L"";
        if (nom[0]) swprintf(t, 128, L"%ls  (%ls)%ls", nom, ipt, marca);
        else swprintf(t, 128, L"%ls%ls", ipt, marca);
        HMENU sub = CreatePopupMenu();
        AppendMenuW(sub, MF_STRING, CMD_DISP + n * 3, pausa ? L"Activar audio" : L"Desactivar audio");
        AppendMenuW(sub, MF_STRING, CMD_DISP + n * 3 + 1, L"Renombrar…");
        AppendMenuW(sub, MF_SEPARATOR, 0, NULL);
        AppendMenuW(sub, MF_STRING, CMD_DISP + n * 3 + 2, L"Bloquear");
        AppendMenuW(m, MF_POPUP, (UINT_PTR)sub, t);
        n++;
    }
    nmenuIPs = n;
    if (!n) AppendMenuW(m, MF_STRING | MF_GRAYED, 0, L"Ningún móvil conectado");
    nmenuBloq = nbloqueados;
    if (nbloqueados) {
        AppendMenuW(m, MF_SEPARATOR, 0, NULL);
        HMENU sub = CreatePopupMenu();
        for (int j = 0; j < nbloqueados; j++) {
            wcscpy(menuBloq[j], bloqueados[j]);
            const wchar_t *nom = alias_de(bloqueados[j]);
            int esIp = wcsncmp(bloqueados[j], L"ip:", 3) == 0;
            const wchar_t *quien = esIp ? bloqueados[j] + 3 : bloqueados[j];
            wchar_t t[96];
            if (nom) swprintf(t, 96, L"Desbloquear %ls  (%ls)", nom, quien);
            else if (esIp) swprintf(t, 96, L"Desbloquear %ls", quien);
            else swprintf(t, 96, L"Desbloquear teléfono %ls", quien);
            AppendMenuW(sub, MF_STRING, CMD_DESBLOQ + j, t);
        }
        AppendMenuW(m, MF_POPUP, (UINT_PTR)sub, L"Bloqueados");
    }
    LeaveCriticalSection(&cs);
}

static void menu_ventana(HWND h) {
    HMENU m = CreatePopupMenu();
    menu_dispositivos(m);
    POINT p; GetCursorPos(&p);
    TrackPopupMenu(m, TPM_LEFTALIGN | TPM_TOPALIGN, p.x, p.y, 0, h, NULL);
    DestroyMenu(m);
}

static void actualizar_estado(HWND h);

/* Cuadro para escribir un nombre. Devuelve 1 con "Guardar" (texto vacío = volver al original). */
static int dlgOk, dlgFin;
static wchar_t dlgTexto[48];

static LRESULT CALLBACK ventana_nombre(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK) { GetDlgItemTextW(h, 10, dlgTexto, 48); dlgOk = 1; DestroyWindow(h); }
        else if (LOWORD(wp) == IDCANCEL) DestroyWindow(h);
        return 0;
    case WM_CLOSE: DestroyWindow(h); return 0;
    case WM_DESTROY: dlgFin = 1; return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static int pedir_nombre(HWND dueno, const wchar_t *titulo, wchar_t *texto) {
    static int registrada = 0;
    HINSTANCE inst = GetModuleHandleW(NULL);
    if (!registrada) {
        WNDCLASSEXW wc = {sizeof wc};
        wc.lpfnWndProc = ventana_nombre;
        wc.hInstance = inst;
        wc.hCursor = LoadCursor(NULL, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"AudioWireNombre";
        RegisterClassExW(&wc);
        registrada = 1;
    }
    DWORD estilo = WS_POPUP | WS_CAPTION | WS_SYSMENU;
    RECT r = {0, 0, S(320), S(118)};
    AdjustWindowRect(&r, estilo, FALSE);
    int an = r.right - r.left, al = r.bottom - r.top;
    HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME, L"AudioWireNombre", titulo, estilo,
                               (GetSystemMetrics(SM_CXSCREEN) - an) / 2, (GetSystemMetrics(SM_CYSCREEN) - al) / 2,
                               an, al, IsWindowVisible(dueno) ? dueno : NULL, NULL, inst, NULL);
    HWND et = CreateWindowExW(0, L"STATIC", L"Nombre para este dispositivo (vacío = el original):", WS_CHILD | WS_VISIBLE,
                              S(14), S(12), S(292), S(20), dlg, NULL, inst, NULL);
    HWND ed = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", texto, WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                              S(14), S(36), S(292), S(26), dlg, (HMENU)10, inst, NULL);
    HWND ok = CreateWindowExW(0, L"BUTTON", L"Guardar", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                              S(122), S(76), S(88), S(28), dlg, (HMENU)IDOK, inst, NULL);
    HWND no = CreateWindowExW(0, L"BUTTON", L"Cancelar", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                              S(218), S(76), S(88), S(28), dlg, (HMENU)IDCANCEL, inst, NULL);
    HFONT f = CreateFontW(-MulDiv(9, dpi, 72), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0,
                          CLEARTYPE_QUALITY, 0, L"Segoe UI");
    HWND hijos[] = {et, ed, ok, no};
    for (int i = 0; i < 4; i++) SendMessageW(hijos[i], WM_SETFONT, (WPARAM)f, TRUE);
    SendMessageW(ed, EM_LIMITTEXT, 47, 0);
    SendMessageW(ed, EM_SETSEL, 0, -1);

    dlgOk = 0; dlgFin = 0;
    if (IsWindowVisible(dueno)) EnableWindow(dueno, FALSE);
    ShowWindow(dlg, SW_SHOW);
    SetForegroundWindow(dlg);
    SetFocus(ed);
    MSG m; int salir = 0;
    while (!dlgFin) {
        if (GetMessageW(&m, NULL, 0, 0) <= 0) { salir = 1; break; }
        if (!IsDialogMessageW(dlg, &m)) { TranslateMessage(&m); DispatchMessageW(&m); }
    }
    EnableWindow(dueno, TRUE);
    if (IsWindowVisible(dueno)) SetForegroundWindow(dueno);
    DeleteObject(f);
    if (salir) PostQuitMessage((int)m.wParam);
    if (dlgOk) { wcsncpy(texto, dlgTexto, 47); texto[47] = 0; }
    return dlgOk;
}

static void renombrar(HWND h, ULONG ip) {
    wchar_t clave[24], actual[48], ipt[16], titulo[64];
    EnterCriticalSection(&cs);
    const Cliente *c = cliente_de(ip);
    clave_de(c ? c->id : NULL, ip, clave);
    etiqueta(ip, actual, 48);
    LeaveCriticalSection(&cs);
    ip_texto(ip, ipt);
    swprintf(titulo, 64, L"Renombrar %ls", ipt);
    if (!pedir_nombre(h, titulo, actual)) return;
    wchar_t *t = actual; while (*t == L' ') t++;  /* sin espacios en los extremos */
    size_t l = wcslen(t); while (l && t[l - 1] == L' ') t[--l] = 0;
    EnterCriticalSection(&cs);
    alias_poner(clave, t);
    LeaveCriticalSection(&cs);
    alias_guardar();
}

static void dispositivo_accion(HWND h, int k, int accion) {
    EnterCriticalSection(&cs);
    if (k >= nmenuIPs) { LeaveCriticalSection(&cs); return; }
    ULONG ip = menuIPs[k];
    wchar_t ipt[16], nom[48], quien[96];
    ip_texto(ip, ipt);
    etiqueta(ip, nom, 48);
    if (nom[0]) swprintf(quien, 96, L"%ls (%ls)", nom, ipt); else wcscpy(quien, ipt);
    if (accion == 0) {
        if (en_lista(pausados, npausados, ip) >= 0) quitar_de(pausados, &npausados, ip);
        else agregar_a(pausados, &npausados, ip);
        LeaveCriticalSection(&cs);
    } else if (accion == 1) {
        LeaveCriticalSection(&cs);
        renombrar(h, ip);
    } else {
        LeaveCriticalSection(&cs);
        wchar_t msg[200];
        swprintf(msg, 200, L"¿Bloquear %ls?\n\nNo va a poder conectarse hasta que lo desbloquees desde Dispositivos.", quien);
        if (MessageBoxW(h, msg, L"AudioWire", MB_YESNO | MB_ICONQUESTION) != IDYES) return;
        EnterCriticalSection(&cs);
        /* Así la lista de bloqueados sigue mostrando su nombre aunque ya no esté conectado. */
        const Cliente *c = cliente_de(ip);
        wchar_t clave[24]; clave_de(c ? c->id : NULL, ip, clave);
        if (nom[0] && !alias_de(clave)) alias_poner(clave, nom);
        bloquear(clave);
        quitar_de(pausados, &npausados, ip);
        for (int i = 0; i < nclientes;)
            if (clientes[i].dir.sin_addr.s_addr == ip) clientes[i] = clientes[--nclientes]; else i++;
        LeaveCriticalSection(&cs);
        bloqueados_guardar();
        alias_guardar();
    }
    actualizar_estado(h);
}

static void desbloquear(HWND h, int j) {
    EnterCriticalSection(&cs);
    if (j < nmenuBloq) desbloquear_clave(menuBloq[j]);
    LeaveCriticalSection(&cs);
    bloqueados_guardar();
    actualizar_estado(h);
}

/* Muestra el código hasta que el móvil lo escribe bien (la ventana se cierra sola) o se
   cancela. Devuelve 1 si quedó emparejado. */
static int emparejar(HWND h, const wchar_t *clave, const wchar_t *quien) {
    unsigned int x; wchar_t msg[320], cod[7];
    EnterCriticalSection(&cs);
    azar(&x, sizeof x);
    snprintf(g_par.codigo, sizeof g_par.codigo, "%06u", x % 1000000u);
    azar(g_par.sal, sizeof g_par.sal);
    wcscpy(g_par.clave, clave);
    g_par.intentos = 0; g_par.listo = 0; g_par.activo = 1;
    for (int i = 0; i < 7; i++) cod[i] = (wchar_t)g_par.codigo[i];
    LeaveCriticalSection(&cs);
    swprintf(msg, 320, L"Escribí este código en AudioWire, en %ls:\n\n%ls\n\n"
             L"Esta ventana se cierra sola cuando quede emparejado.", quien, cod);
    MessageBoxW(h, msg, TITULO_CODIGO, MB_OKCANCEL | MB_ICONINFORMATION | MB_SETFOREGROUND | MB_TOPMOST);
    EnterCriticalSection(&cs);
    int listo = g_par.listo, intentos = g_par.intentos;
    g_par.activo = 0;
    SecureZeroMemory(g_par.codigo, sizeof g_par.codigo);
    if (!listo) { wcscpy(g_pospuesto, clave); g_pospuestoHasta = GetTickCount64() + 60000; }
    LeaveCriticalSection(&cs);
    if (!listo && intentos >= MAX_INTENTOS)
        MessageBoxW(h, L"El código se escribió mal demasiadas veces. Volvé a conectar el móvil para probar con uno nuevo.",
                    L"AudioWire", MB_ICONWARNING | MB_SETFOREGROUND | MB_TOPMOST);
    return listo;
}

/* Un móvil nuevo pidió audio: si se acepta, se empareja con un código y queda recordado;
   si no, queda bloqueado. Las apps viejas (sin id) solo se aceptan por esta sesión. */
static void pedir_permiso(HWND h, ULONG ip) {
    wchar_t clave[24], nom[48], ipt[16], quien[96], msg[260];
    EnterCriticalSection(&cs);
    wcscpy(clave, g_preguntando);
    etiqueta(ip, nom, 48);
    LeaveCriticalSection(&cs);
    if (!clave[0]) return;
    ip_texto(ip, ipt);
    if (nom[0]) swprintf(quien, 96, L"%ls (%ls)", nom, ipt); else wcscpy(quien, ipt);
    swprintf(msg, 260, L"¿Dejar que %ls escuche el audio de esta PC?\n\nSi no lo conocés, elegí No y queda bloqueado.", quien);
    int si = MessageBoxW(h, msg, L"AudioWire", MB_YESNO | MB_ICONQUESTION | MB_SETFOREGROUND | MB_TOPMOST) == IDYES;
    if (si && wcsncmp(clave, L"ip:", 3) != 0) {
        emparejar(h, clave, quien);
        EnterCriticalSection(&cs);
        g_preguntando[0] = 0;
        LeaveCriticalSection(&cs);
        actualizar_estado(h);
        return;
    }
    EnterCriticalSection(&cs);
    if (si) {
        if (!permitido(clave) && npermitidos < MAX_LISTA) {
            wcscpy(permitidos[npermitidos], clave);
            npermitidos++;
        }
    } else {
        if (nom[0] && !alias_de(clave)) alias_poner(clave, nom);
        bloquear(clave);
        for (int i = 0; i < nclientes;)
            if (clientes[i].dir.sin_addr.s_addr == ip) clientes[i] = clientes[--nclientes]; else i++;
    }
    g_preguntando[0] = 0;
    LeaveCriticalSection(&cs);
    if (!si) { bloqueados_guardar(); alias_guardar(); }
    actualizar_estado(h);
}

static void menu_bandeja(HWND h) {
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, CMD_ABRIR, L"Abrir AudioWire");
    AppendMenuW(m, MF_STRING | (g_vol == 0 ? MF_CHECKED : 0), CMD_SILENCIAR, L"Silenciar");
    HMENU d = CreatePopupMenu();
    menu_dispositivos(d);
    AppendMenuW(m, MF_POPUP, (UINT_PTR)d, L"Dispositivos");
    HMENU c = CreatePopupMenu();
    menu_compresion(c);
    AppendMenuW(m, MF_POPUP, (UINT_PTR)c, L"Compresión");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, CMD_SALIR, L"Salir");
    SetMenuDefaultItem(m, CMD_ABRIR, FALSE);
    POINT p; GetCursorPos(&p);
    SetForegroundWindow(h);
    TrackPopupMenu(m, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, p.x, p.y, 0, h, NULL);
    PostMessageW(h, WM_NULL, 0, 0);
    DestroyMenu(m);
}

static void crear_fotogramas(void) {
    int k = (2 * dpi + 48) / 96; if (k < 1) k = 1;
    sprW = SPR_W * k; sprH = SPR_H * k;
    BITMAPINFO bi = {0};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = sprW; bi.bmiHeader.biHeight = -sprH;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    for (int m = 0; m < 2; m++)
        for (int f = 0; f < SPR_N; f++) {
            unsigned int *px;
            fotogramas[m][f] = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, (void **)&px, NULL, 0);
            for (int y = 0; y < sprH; y++)
                for (int x = 0; x < sprW; x++)
                    px[y * sprW + x] = SPR[m][f][(y / k) * SPR_W + x / k];
        }
}

static HFONT fuente(int pt, int peso) {
    return CreateFontW(-MulDiv(pt, dpi, 72), 0, 0, 0, peso, 0, 0, 0, DEFAULT_CHARSET, 0, 0,
                       CLEARTYPE_QUALITY, 0, L"Segoe UI");
}

static void texto(HDC dc, HFONT f, COLORREF col, const wchar_t *t, int y, int alto, int ancho) {
    RECT r = {S(16), y, ancho - S(16), y + alto};
    SelectObject(dc, f);
    SetTextColor(dc, col);
    DrawTextW(dc, t, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
}

static void pintar(HWND h) {
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(h, &ps);
    RECT rc; GetClientRect(h, &rc);
    FillRect(memDC, &rc, brFondo);

    HDC sdc = CreateCompatibleDC(hdc);
    HGDIOBJ viejo = SelectObject(sdc, fotogramas[modo][cuadro]);
    BLENDFUNCTION bf = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    AlphaBlend(memDC, (rc.right - sprW) / 2, S(18), sprW, sprH, sdc, 0, 0, sprW, sprH, bf);
    SelectObject(sdc, viejo); DeleteDC(sdc);

    SetBkMode(memDC, TRANSPARENT);
    int y = y_base();
    texto(memDC, fIP, COL_TEXTO, txtIP, y, S(44), rc.right);
    texto(memDC, fEstado, colEstado, txtEstado, y + S(46), S(24), rc.right);
    texto(memDC, fDisp, COL_SUAVE, txtDisp, y + S(72), S(20), rc.right);
    pintar_volumen(memDC, rc.right);

    BitBlt(hdc, ps.rcPaint.left, ps.rcPaint.top, ps.rcPaint.right - ps.rcPaint.left,
           ps.rcPaint.bottom - ps.rcPaint.top, memDC, ps.rcPaint.left, ps.rcPaint.top, SRCCOPY);
    EndPaint(h, &ps);
}

static void actualizar_estado(HWND h) {
    ULONGLONG ahora = GetTickCount64();
    wchar_t ip[32], est[96], disp[300]; COLORREF col;

    if (ahora - tIP > 5000 || !txtIP[0]) { ip_local(ip, 32); tIP = ahora; } else wcscpy(ip, txtIP);

    EnterCriticalSection(&cs);
    purgar(ahora);
    int n = 0;
    for (int i = 0; i < nclientes; i++) if (clientes[i].ok) n++;
    int sonando = n > 0 && ahora - g_ultimoEnvio < 1000;
    if (g_rate && wcsncmp(g_disp, L"No ", 3) != 0)
        swprintf(disp, 300, L"%ls  ·  %ld kHz", g_disp, (long)(g_rate / 1000));
    else wcscpy(disp, g_disp);
    int errRed = g_errRed[0] != 0;
    if (errRed) swprintf(est, 96, L"●  %ls", g_errRed);
    int hayBloq = nbloqueados > 0;
    LeaveCriticalSection(&cs);

    wchar_t moviles[24];
    if (n == 1) wcscpy(moviles, L"1 móvil"); else swprintf(moviles, 24, L"%d móviles", n);
    if (errRed) col = COL_ERROR;
    else if (sonando) { swprintf(est, 96, L"●  Transmitiendo · %ls", moviles); col = COL_ACENTO; }
    else if (n) { swprintf(est, 96, L"●  Conectado · %ls", moviles); col = COL_TEXTO; }
    else { wcscpy(est, L"●  Esperando"); col = COL_SUAVE; }
    estadoClic = !errRed && (n || hayBloq);
    if (estadoClic) wcscat(est, L"  ▾");

    int nuevoModo = sonando ? 1 : 0;
    if (nuevoModo != modo) {
        modo = nuevoModo; cuadro = 0;
        SetTimer(h, T_ANIM, modo ? 90 : 140, NULL);
    }
    if (wcscmp(ip, txtIP) || wcscmp(est, txtEstado) || wcscmp(disp, txtDisp) || col != colEstado) {
        wcscpy(txtIP, ip); wcscpy(txtEstado, est); wcscpy(txtDisp, disp); colEstado = col;
        if (!enBandeja) InvalidateRect(h, NULL, FALSE);
    }
    bandeja_actualizar(sonando);
}

static LRESULT CALLBACK ventana(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        HDC dc = GetDC(h);
        RECT rc; GetClientRect(h, &rc);
        memDC = CreateCompatibleDC(dc);
        memBmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
        memViejo = SelectObject(memDC, memBmp);
        ReleaseDC(h, dc);
        actualizar_estado(h);
        SetTimer(h, T_ANIM, 140, NULL);
        SetTimer(h, T_ESTADO, 500, NULL);
        return 0;
    }
    case WM_TIMER:
        if (wp == T_ANIM) {
            if (enBandeja || IsIconic(h)) return 0;
            cuadro = (cuadro + 1) % SPR_N;
            RECT rc; GetClientRect(h, &rc);
            RECT r = {(rc.right - sprW) / 2, S(18), (rc.right + sprW) / 2, S(18) + sprH};
            InvalidateRect(h, &r, FALSE);
        } else actualizar_estado(h);
        return 0;
    case WM_LBUTTONDOWN: {
        int x = (short)LOWORD(lp), y = (short)HIWORD(lp);
        if (en_icono(x, y)) {
            if (g_vol) { volPrevio = g_vol; g_vol = 0; } else g_vol = volPrevio ? volPrevio : 100;
            vol_guardar(); InvalidateRect(h, NULL, FALSE);
        } else if (en_volumen(h, x, y)) { arrastrando = 1; SetCapture(h); vol_desde_x(h, x); InvalidateRect(h, NULL, FALSE); }
        else if (en_estado(h, x, y)) menu_ventana(h);
        return 0;
    }
    case WM_LBUTTONDBLCLK:
        if (en_volumen(h, (short)LOWORD(lp), (short)HIWORD(lp))) { g_vol = 100; vol_guardar(); InvalidateRect(h, NULL, FALSE); }
        return 0;
    case WM_MOUSEMOVE:
        if (arrastrando) vol_desde_x(h, (short)LOWORD(lp));
        return 0;
    case WM_LBUTTONUP:
        if (arrastrando) { arrastrando = 0; ReleaseCapture(); vol_guardar(); InvalidateRect(h, NULL, FALSE); }
        return 0;
    case WM_CAPTURECHANGED:
        if (arrastrando) { arrastrando = 0; vol_guardar(); InvalidateRect(h, NULL, FALSE); }
        return 0;
    case WM_MOUSEWHEEL:
        vol_sumar(h, (short)HIWORD(wp) > 0 ? 5 : -5);
        return 0;
    case WM_KEYDOWN:
        if (wp == VK_RIGHT || wp == VK_UP) vol_sumar(h, 5);
        else if (wp == VK_LEFT || wp == VK_DOWN) vol_sumar(h, -5);
        return 0;
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            POINT p; GetCursorPos(&p); ScreenToClient(h, &p);
            SetCursor(LoadCursor(NULL, en_volumen(h, p.x, p.y) || en_icono(p.x, p.y) || en_estado(h, p.x, p.y) || arrastrando ? IDC_HAND : IDC_ARROW));
            return TRUE;
        }
        break;
    case WM_SIZE:
        if (wp == SIZE_MINIMIZED && !enBandeja) a_bandeja(h);
        return 0;
    case WM_BANDEJA:
        if (lp == WM_LBUTTONUP || lp == WM_LBUTTONDBLCLK) restaurar(h);
        else if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) menu_bandeja(h);
        return 0;
    case WM_MOSTRAR:
        restaurar(h);
        return 0;
    case WM_PEDIR:
        pedir_permiso(h, (ULONG)lp);
        return 0;
    case WM_EMPAREJADO: {
        /* Llega mientras la ventana del código está abierta (su bucle sigue atendiendo esta). */
        HWND d = FindWindowW(L"#32770", TITULO_CODIGO);
        if (d) PostMessageW(d, WM_COMMAND, IDOK, 0);
        return 0;
    }
    case WM_VOLREMOTO:
        vol_guardar();
        InvalidateRect(h, NULL, FALSE);
        return 0;
    case WM_COMMAND:
        if (LOWORD(wp) == CMD_ABRIR) restaurar(h);
        else if (LOWORD(wp) == CMD_SALIR) DestroyWindow(h);
        else if (LOWORD(wp) == CMD_SILENCIAR) {
            if (g_vol) { volPrevio = g_vol; g_vol = 0; } else g_vol = volPrevio ? volPrevio : 100;
            vol_guardar(); InvalidateRect(h, NULL, FALSE);
        } else if (LOWORD(wp) >= CMD_DISP && LOWORD(wp) < CMD_DISP + MAX_CLIENTES * 3)
            dispositivo_accion(h, (LOWORD(wp) - CMD_DISP) / 3, (LOWORD(wp) - CMD_DISP) % 3);
        else if (LOWORD(wp) >= CMD_DESBLOQ && LOWORD(wp) < CMD_DESBLOQ + MAX_LISTA)
            desbloquear(h, LOWORD(wp) - CMD_DESBLOQ);
        else if (LOWORD(wp) >= CMD_KBPS && LOWORD(wp) < CMD_KBPS + N_KBPS) {
            g_opusKbps = KBPS_OPC[LOWORD(wp) - CMD_KBPS]; comp_guardar();
        } else if (LOWORD(wp) == CMD_RAPIDO) { g_opusRapido = !g_opusRapido; comp_guardar(); }
        else if (LOWORD(wp) == CMD_FEC) { g_opusFec = !g_opusFec; comp_guardar(); }
        return 0;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: pintar(h); return 0;
    case WM_DESTROY:
        if (enBandeja) Shell_NotifyIconW(NIM_DELETE, &nid);
        PostQuitMessage(0);
        return 0;
    }
    if (msg == WM_TASKBAR_CREADA && enBandeja) {
        Shell_NotifyIconW(NIM_ADD, &nid);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmd, int show) {
    (void)prev; (void)cmd;
    SetProcessDPIAware();
    HDC sdc = GetDC(NULL); dpi = GetDeviceCaps(sdc, LOGPIXELSY); ReleaseDC(NULL, sdc);

    CreateMutexW(NULL, TRUE, L"AudioWire_instancia_unica");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND otra = FindWindowW(L"AudioWire", NULL);
        if (otra) { AllowSetForegroundWindow(ASFW_ANY); PostMessageW(otra, WM_MOSTRAR, 0, 0); }
        return 0;
    }

    WSADATA w; WSAStartup(MAKEWORD(2, 2), &w);
    InitializeCriticalSection(&cs);
    bloqueados_cargar();
    alias_cargar();
    llaves_cargar();
    timeBeginPeriod(1);
    CreateThread(NULL, 0, hilo_red, NULL, 0, NULL);
    CreateThread(NULL, 0, hilo_captura, NULL, 0, NULL);

    crear_fotogramas();
    fIP = fuente(24, FW_BOLD);
    fEstado = fuente(11, FW_NORMAL);
    fDisp = fuente(8, FW_NORMAL);
    vol_cargar();
    comp_cargar();
    brFondo = CreateSolidBrush(COL_FONDO);

    WM_TASKBAR_CREADA = RegisterWindowMessageW(L"TaskbarCreated");
    int ci = GetSystemMetrics(SM_CXSMICON), cj = GetSystemMetrics(SM_CYSMICON);
    icoIdle = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, ci, cj, 0);
    icoActivo = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(2), IMAGE_ICON, ci, cj, 0);

    WNDCLASSEXW wc = {sizeof wc};
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = ventana;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hIconSm = wc.hIcon;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.lpszClassName = L"AudioWire";
    RegisterClassExW(&wc);

    DWORD estilo = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT r = {0, 0, S(340), S(18) + sprH + S(8) + S(138)};
    AdjustWindowRect(&r, estilo, FALSE);
    int ancho = r.right - r.left, alto = r.bottom - r.top;
    HWND h = CreateWindowExW(0, L"AudioWire", L"AudioWire", estilo,
                             (GetSystemMetrics(SM_CXSCREEN) - ancho) / 2, (GetSystemMetrics(SM_CYSCREEN) - alto) / 2,
                             ancho, alto, NULL, NULL, inst, NULL);
    g_ventana = h;
    ShowWindow(h, show);

    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageW(&m); }
    ExitProcess(0);
}
