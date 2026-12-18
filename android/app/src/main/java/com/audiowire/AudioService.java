package com.audiowire;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.ServiceInfo;
import android.media.AudioAttributes;
import android.media.AudioFormat;
import android.media.AudioTrack;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaCodecList;
import android.media.MediaFormat;
import android.net.wifi.WifiManager;
import android.os.Build;
import android.os.IBinder;
import android.os.PowerManager;
import android.os.Process;
import android.provider.Settings;

import android.os.SystemClock;

import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.net.DatagramPacket;
import java.net.DatagramSocket;
import java.net.InetAddress;
import java.net.SocketTimeoutException;
import java.security.GeneralSecurityException;
import java.security.SecureRandom;
import java.util.Arrays;
import java.util.concurrent.atomic.AtomicBoolean;

import javax.crypto.Mac;
import javax.crypto.spec.SecretKeySpec;
import java.util.concurrent.atomic.AtomicInteger;

public class AudioService extends Service {

    public static final String EXTRA_IP = "ip";
    public static final int PUERTO = 5005;
    private static final String CANAL_ID = "audiowire";
    private static final byte[] ADIOS = {'S', 'W', 'X', 'B'};
    /* Le avisa al PC que este móvil decodifica Opus (los PCs viejos lo ignoran). */
    private static final byte[] OPUS = {'S', 'W', 'X', 'O'};

    public static volatile String estado = "";
    public static volatile boolean activo = false;
    public static volatile String nombrePc = null;
    /* Volumen de AudioWire en el PC (0..150), o -1 si el PC es viejo y no lo informa. */
    public static volatile int volPc = -1;
    /* Volumen que la pantalla pide mandar al PC, o -1 si no hay nada pendiente. */
    public static final AtomicInteger volPedido = new AtomicInteger(-1);
    /* Emparejamiento: el PC aceptó este móvil y espera el código que muestra en pantalla.
       La pantalla deja el código escrito en codigoIngresado; codigoMal avisa si el PC lo rechazó. */
    public static volatile boolean pideCodigo = false;
    public static volatile boolean codigoMal = false;
    public static volatile String codigoIngresado = null;

    /* Búfer pedido en ms (lo elige la pantalla; si cambia, la pista se rehace sola). */
    public static final int BUFER_MIN = 20, BUFER_MAX = 200;
    public static volatile int buferMs = 60;
    /* Latencia fija: 0 libre, 1 ajustada (mitad del búfer), 2 muy ajustada (~20 ms). */
    public static volatile int modoLatencia = 0;
    /* Lo que se muestra en pantalla: búfer real que dio Android y audio en cola, en ms (-1 si no hay pista). */
    public static volatile int buferRealMs = -1, colaMs = -1;

    private static final SecureRandom AZAR = new SecureRandom();

    private AtomicBoolean vivo;
    private Thread hilo;
    private WifiManager.WifiLock wifiLock;
    private PowerManager.WakeLock wakeLock;

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        final String ip = intent != null ? intent.getStringExtra(EXTRA_IP) : null;
        if (ip == null) {
            stopSelf();
            return START_NOT_STICKY;
        }
        String quien = nombrePc != null ? nombrePc : ip;
        SharedPreferences cfg = getSharedPreferences("config", MODE_PRIVATE);
        buferMs = Math.max(BUFER_MIN, Math.min(BUFER_MAX, cfg.getInt("bufer_ms", buferMs)));
        modoLatencia = Math.max(0, Math.min(2, cfg.getInt("modo_latencia", modoLatencia)));
        iniciarPrimerPlano(quien);
        adquirirLocks();
        detenerHilo();

        final AtomicBoolean flag = new AtomicBoolean(true);
        vivo = flag;
        activo = true;
        hilo = new Thread(new Runnable() {
            @Override
            public void run() {
                bucle(ip, quien, flag);
            }
        }, "AudioWire");
        hilo.start();
        return START_NOT_STICKY;
    }

    @Override
    public void onDestroy() {
        detenerHilo();
        activo = false;
        estado = getString(R.string.estado_desconectado);
        if (wifiLock != null && wifiLock.isHeld()) wifiLock.release();
        if (wakeLock != null && wakeLock.isHeld()) wakeLock.release();
        super.onDestroy();
    }

    private void detenerHilo() {
        if (vivo != null) vivo.set(false);
        if (hilo != null) {
            try { hilo.join(800); } catch (InterruptedException e) { Thread.currentThread().interrupt(); }
            hilo = null;
        }
    }

    @SuppressWarnings("deprecation")
    private void adquirirLocks() {
        if (wifiLock == null) {
            WifiManager wm = (WifiManager) getApplicationContext().getSystemService(Context.WIFI_SERVICE);
            int modo = Build.VERSION.SDK_INT >= 29 ? WifiManager.WIFI_MODE_FULL_LOW_LATENCY
                                                   : WifiManager.WIFI_MODE_FULL_HIGH_PERF;
            wifiLock = wm.createWifiLock(modo, "AudioWire:wifi");
            wifiLock.setReferenceCounted(false);
            wifiLock.acquire();
        }
        if (wakeLock == null) {
            PowerManager pm = (PowerManager) getSystemService(Context.POWER_SERVICE);
            wakeLock = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "AudioWire:cpu");
            wakeLock.setReferenceCounted(false);
            wakeLock.acquire();
        }
    }

    @SuppressWarnings("deprecation")
    private void iniciarPrimerPlano(String ip) {
        NotificationManager nm = (NotificationManager) getSystemService(Context.NOTIFICATION_SERVICE);
        Notification.Builder b;
        if (Build.VERSION.SDK_INT >= 26) {
            nm.createNotificationChannel(new NotificationChannel(CANAL_ID, getString(R.string.canal_reproduccion),
                    NotificationManager.IMPORTANCE_LOW));
            b = new Notification.Builder(this, CANAL_ID);
        } else {
            b = new Notification.Builder(this);
        }
        PendingIntent pi = PendingIntent.getActivity(this, 0,
                new Intent(this, MainActivity.class), PendingIntent.FLAG_IMMUTABLE);
        Notification n = b.setContentTitle("AudioWire")
                .setContentText(getString(R.string.notif_conectado, ip))
                .setSmallIcon(android.R.drawable.ic_media_play)
                .setContentIntent(pi)
                .setOngoing(true)
                .build();
        if (Build.VERSION.SDK_INT >= 29) {
            startForeground(1, n, ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PLAYBACK);
        } else {
            startForeground(1, n);
        }
    }

    /* El nombre del teléfono: el de Ajustes y, si no hay, la marca y el modelo. */
    private String nombreDispositivo() {
        String n = null;
        try {
            if (Build.VERSION.SDK_INT >= 25)
                n = Settings.Global.getString(getContentResolver(), Settings.Global.DEVICE_NAME);
            if (n == null || n.trim().isEmpty())
                n = Settings.Secure.getString(getContentResolver(), "bluetooth_name");
        } catch (RuntimeException ignored) { }
        if (n == null || n.trim().isEmpty()) {
            String marca = Build.MANUFACTURER == null ? "" : Build.MANUFACTURER;
            String modelo = Build.MODEL == null ? "" : Build.MODEL;
            n = modelo.toLowerCase().startsWith(marca.toLowerCase()) ? modelo : marca + " " + modelo;
        }
        return n.trim();
    }

    /* El ANDROID_ID del teléfono, cortado a 16 caracteres ("" si no se puede leer). */
    private String idTelefono() {
        String id = null;
        try { id = Settings.Secure.getString(getContentResolver(), Settings.Secure.ANDROID_ID); }
        catch (RuntimeException ignored) { }
        if (id == null) id = "";
        if (id.length() > 16) id = id.substring(0, 16);
        return id;
    }

    /* Mismo id que lee el PC: solo letras y números. */
    private String idComoLoVeElPc() {
        StringBuilder b = new StringBuilder();
        for (char c : idTelefono().toCharArray())
            if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) b.append(c);
        return b.toString();
    }

    private static byte[] hmac(byte[] clave, byte[]... partes) throws GeneralSecurityException {
        Mac m = Mac.getInstance("HmacSHA256");
        m.init(new SecretKeySpec(clave, "HmacSHA256"));
        for (byte[] p : partes) m.update(p);
        return m.doFinal();
    }

    private static String hex(byte[] b) {
        StringBuilder s = new StringBuilder();
        for (byte x : b) s.append(String.format("%02x", x & 0xFF));
        return s.toString();
    }

    private static byte[] deHex(String h) {
        if (h == null || h.length() != 64) return null;
        byte[] b = new byte[32];
        for (int i = 0; i < 32; i++) {
            int a = Character.digit(h.charAt(2 * i), 16), c = Character.digit(h.charAt(2 * i + 1), 16);
            if (a < 0 || c < 0) return null;
            b[i] = (byte) (a << 4 | c);
        }
        return b;
    }

    /* La llave que este móvil comparte con cada PC, por el id que manda el PC. */
    private byte[] llave(byte[] idPc) {
        return deHex(getSharedPreferences("llaves", MODE_PRIVATE).getString(hex(idPc), null));
    }

    /* "SWXR" + HMAC(llave, "AWres" + id del PC + desafío); "SWXN" si no hay llave para este PC. */
    private byte[] responderReto(byte[] idPc, byte[] reto) {
        byte[] k = llave(idPc);
        if (k == null) return new byte[] {'S', 'W', 'X', 'N'};
        try {
            byte[] firma = hmac(k, "AWres".getBytes(StandardCharsets.US_ASCII), idPc, reto);
            byte[] out = new byte[36];
            out[0] = 'S'; out[1] = 'W'; out[2] = 'X'; out[3] = 'R';
            System.arraycopy(firma, 0, out, 4, 32);
            return out;
        } catch (GeneralSecurityException e) {
            return null;
        }
    }

    /* Primera vez con un PC: se crea una llave al azar y se le manda cifrada con el código.
       "SWXE" + llave XOR HMAC(k, "E") + 16 bytes de HMAC(k, "M" + cifrada),
       con k = HMAC(código, "AWpar" + sal + id). */
    private byte[] emparejar(String codigo, byte[] idPc, byte[] sal) {
        try {
            byte[] k = hmac(codigo.getBytes(StandardCharsets.US_ASCII), "AWpar".getBytes(StandardCharsets.US_ASCII),
                    sal, idComoLoVeElPc().getBytes(StandardCharsets.US_ASCII));
            byte[] llave = new byte[32];
            AZAR.nextBytes(llave);
            byte[] e = hmac(k, new byte[] {'E'});
            byte[] cifrada = new byte[32];
            for (int i = 0; i < 32; i++) cifrada[i] = (byte) (llave[i] ^ e[i]);
            byte[] mac = hmac(k, new byte[] {'M'}, cifrada);
            byte[] out = new byte[52];
            out[0] = 'S'; out[1] = 'W'; out[2] = 'X'; out[3] = 'E';
            System.arraycopy(cifrada, 0, out, 4, 32);
            System.arraycopy(mac, 0, out, 36, 16);
            getSharedPreferences("llaves", MODE_PRIVATE).edit().putString(hex(idPc), hex(llave)).apply();
            Arrays.fill(llave, (byte) 0);
            return out;
        } catch (GeneralSecurityException e) {
            return null;
        }
    }

    /* "SWXH" + id del teléfono + "\n" + nombre. Cabe en 64 bytes, que es lo que lee el PC
       (uno viejo descarta un saludo más largo); un PC viejo ignora lo que sigue a "SWXH". */
    private byte[] saludo() {
        String id = idTelefono();
        byte[] cab = ("SWXH" + id + "\n").getBytes(StandardCharsets.US_ASCII);
        String nombre = nombreDispositivo();
        byte[] nb = nombre.getBytes(StandardCharsets.UTF_8);
        int lugar = 64 - cab.length;
        while (nb.length > lugar && nombre.length() > 0) {
            nombre = nombre.substring(0, nombre.offsetByCodePoints(nombre.length(), -1));
            nb = nombre.getBytes(StandardCharsets.UTF_8);
        }
        byte[] out = new byte[cab.length + nb.length];
        System.arraycopy(cab, 0, out, 0, cab.length);
        System.arraycopy(nb, 0, out, cab.length, nb.length);
        return out;
    }

    private static int leer32(byte[] b, int p) {
        return (b[p] & 0xFF) | (b[p + 1] & 0xFF) << 8 | (b[p + 2] & 0xFF) << 16 | (b[p + 3] & 0xFF) << 24;
    }

    private AudioTrack crearPista(int rate, int canales, int ms) {
        int mascara = canales == 1 ? AudioFormat.CHANNEL_OUT_MONO : AudioFormat.CHANNEL_OUT_STEREO;
        int minBuf = AudioTrack.getMinBufferSize(rate, mascara, AudioFormat.ENCODING_PCM_16BIT);
        int deseado = rate * canales * 2 * ms / 1000;
        AudioTrack.Builder b = new AudioTrack.Builder()
                .setAudioAttributes(new AudioAttributes.Builder()
                        .setUsage(AudioAttributes.USAGE_MEDIA)
                        .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
                        .build())
                .setAudioFormat(new AudioFormat.Builder()
                        .setSampleRate(rate)
                        .setChannelMask(mascara)
                        .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                        .build())
                .setTransferMode(AudioTrack.MODE_STREAM)
                .setBufferSizeInBytes(Math.max(minBuf, deseado));
        if (Build.VERSION.SDK_INT >= 26) b.setPerformanceMode(AudioTrack.PERFORMANCE_MODE_LOW_LATENCY);
        AudioTrack t = b.build();
        t.play();
        return t;
    }

    private static boolean tieneOpus() {
        try {
            for (MediaCodecInfo i : new MediaCodecList(MediaCodecList.REGULAR_CODECS).getCodecInfos()) {
                if (i.isEncoder()) continue;
                for (String t : i.getSupportedTypes())
                    if (t.equalsIgnoreCase(MediaFormat.MIMETYPE_AUDIO_OPUS)) return true;
            }
        } catch (RuntimeException ignored) { }
        return false;
    }

    private static ByteBuffer largo64(long v) {
        ByteBuffer b = ByteBuffer.allocate(8).order(ByteOrder.nativeOrder());
        b.putLong(v).flip();
        return b;
    }

    private static MediaCodec crearDecoder(int rate, int canales) throws IOException {
        ByteBuffer cab = ByteBuffer.allocate(19).order(ByteOrder.LITTLE_ENDIAN);
        cab.put("OpusHead".getBytes(StandardCharsets.US_ASCII)).put((byte) 1).put((byte) canales)
                .putShort((short) 0).putInt(rate).putShort((short) 0).put((byte) 0).flip();
        MediaFormat f = MediaFormat.createAudioFormat(MediaFormat.MIMETYPE_AUDIO_OPUS, rate, canales);
        f.setByteBuffer("csd-0", cab);
        f.setByteBuffer("csd-1", largo64(0));
        f.setByteBuffer("csd-2", largo64(80_000_000L));
        MediaCodec d = MediaCodec.createDecoderByType(MediaFormat.MIMETYPE_AUDIO_OPUS);
        d.configure(f, null, null, 0);
        d.start();
        return d;
    }

    private final MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
    private byte[] pcm = new byte[8192];
    private long pts = 0;

    /* Pasa un paquete Opus al decoder y escribe en la pista lo que ya salió, sin pasar de "libre" frames.
       Devuelve los frames escritos. */
    private int decodificar(MediaCodec d, byte[] b, int off, int len, AudioTrack pista, int libre, int bytesFrame) {
        int in = d.dequeueInputBuffer(5000);
        if (in >= 0) {
            ByteBuffer ib = d.getInputBuffer(in);
            ib.clear();
            ib.put(b, off, len);
            d.queueInputBuffer(in, 0, len, pts, 0);
            pts += 10_000;
        }
        int escritos = 0;
        for (;;) {
            int o = d.dequeueOutputBuffer(info, 0);
            if (o == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED || o == MediaCodec.INFO_OUTPUT_BUFFERS_CHANGED) continue;
            if (o < 0) break;
            ByteBuffer ob = d.getOutputBuffer(o);
            int tam = info.size;
            if (ob != null && tam > 0) {
                if (pcm.length < tam) pcm = new byte[tam];
                ob.position(info.offset);
                ob.get(pcm, 0, tam);
                int f = tam / bytesFrame;
                if (escritos + f <= libre) {
                    int w = pista.write(pcm, 0, f * bytesFrame);
                    if (w > 0) escritos += w / bytesFrame;
                }
            }
            d.releaseOutputBuffer(o, false);
        }
        return escritos;
    }

    private void bucle(String ip, String quien, AtomicBoolean vivo) {
        Process.setThreadPriority(Process.THREAD_PRIORITY_URGENT_AUDIO);
        estado = getString(R.string.estado_conectando, quien);
        volPc = -1;
        volPedido.set(-1);
        DatagramSocket s = null;
        AudioTrack pista = null;
        MediaCodec dec = null;
        try {
            InetAddress dir = InetAddress.getByName(ip);
            s = new DatagramSocket();
            s.setSoTimeout(200);
            byte[] saludo = saludo();
            DatagramPacket hola = new DatagramPacket(saludo, saludo.length, dir, PUERTO);
            DatagramPacket conOpus = tieneOpus() ? new DatagramPacket(OPUS, OPUS.length, dir, PUERTO) : null;
            boolean esOpus = false;
            byte[] buf = new byte[2048];
            byte[] silencio = new byte[2048];
            DatagramPacket p = new DatagramPacket(buf, buf.length);

            long ultimoHola = 0, ultimaRespuesta = 0, ultimoAudio = 0, ultimoEstado = 0, ultimaEspera = 0;
            int rate = 0, canales = 0, seqEsperado = 0, escritos = 0, capacidad = 0, buferPista = 0;
            long excesoDesde = 0; /* desde cuándo la cola está por encima del objetivo (0 = no lo está) */
            buferRealMs = -1;
            colaMs = -1;
            boolean haySeq = false;
            byte[] idPcPar = null, salPar = null; /* de "SWXK": con qué PC y sal emparejar */
            pideCodigo = false;
            codigoMal = false;
            codigoIngresado = null;

            while (vivo.get()) {
                long ahora = SystemClock.elapsedRealtime();
                if (ahora - ultimoHola >= 1000) {
                    try {
                        s.send(hola);
                        if (conOpus != null) s.send(conOpus);
                    } catch (IOException ignored) { }
                    ultimoHola = ahora;
                }
                String cod = codigoIngresado;
                if (cod != null) {
                    codigoIngresado = null;
                    byte[] e = idPcPar != null ? emparejar(cod, idPcPar, salPar) : null;
                    if (e != null) {
                        try {
                            s.send(new DatagramPacket(e, e.length, dir, PUERTO));
                        } catch (IOException ignored) { }
                    }
                }
                int v = volPedido.getAndSet(-1);
                if (v >= 0) {
                    byte[] pedido = {'S', 'W', 'X', 'V', (byte) v};
                    try {
                        s.send(new DatagramPacket(pedido, pedido.length, dir, PUERTO));
                    } catch (IOException ignored) { }
                }
                if (ahora - ultimoEstado >= 250) {
                    ultimoEstado = ahora;
                    if (ultimaRespuesta == 0) estado = getString(R.string.estado_conectando, quien);
                    else if (ahora - ultimaRespuesta > 3000) estado = getString(R.string.estado_sin_respuesta, quien);
                    else if (pideCodigo) estado = codigoMal
                            ? getString(R.string.estado_codigo_mal, quien)
                            : getString(R.string.estado_pide_codigo, quien);
                    else if (ahora - ultimaEspera < 3000) estado = getString(R.string.estado_esperando, quien);
                    else if (ahora - ultimoAudio < 1000) estado = getString(R.string.estado_reproduciendo, quien);
                    else estado = getString(R.string.estado_sin_sonido, quien);
                }

                p.setLength(buf.length);
                try {
                    s.receive(p);
                } catch (SocketTimeoutException e) {
                    continue;
                } catch (IOException e) {
                    try { Thread.sleep(200); } catch (InterruptedException ie) { break; }
                    continue;
                }
                if (!dir.equals(p.getAddress())) continue;
                int n = p.getLength();
                if (n < 4 || buf[0] != 'S' || buf[1] != 'W') continue;
                if (buf[2] == 'X' && buf[3] == 'C' && n >= 28) {
                    /* Desafío de un PC emparejado: se firma con la llave de ese PC. */
                    ultimaRespuesta = ahora;
                    pideCodigo = false;
                    byte[] r = responderReto(Arrays.copyOfRange(buf, 4, 12), Arrays.copyOfRange(buf, 12, 28));
                    if (r != null) {
                        try {
                            s.send(new DatagramPacket(r, r.length, dir, PUERTO));
                        } catch (IOException ignored) { }
                    }
                    continue;
                }
                if (buf[2] == 'X' && buf[3] == 'K' && n >= 28) {
                    /* El PC aceptó este móvil y muestra un código para emparejar. */
                    ultimaRespuesta = ahora;
                    ultimaEspera = ahora;
                    idPcPar = Arrays.copyOfRange(buf, 4, 12);
                    salPar = Arrays.copyOfRange(buf, 12, 28);
                    pideCodigo = true;
                    continue;
                }
                if (buf[2] == 'X' && buf[3] == 'F') {
                    ultimaRespuesta = ahora;
                    codigoMal = true;
                    continue;
                }
                if (buf[2] == 'X' && buf[3] == 'P') {
                    pideCodigo = false;
                    codigoMal = false;
                    ultimaRespuesta = ahora;
                    ultimaEspera = 0;
                    /* Un PC nuevo agrega su volumen; uno viejo manda solo "SWXP". */
                    if (n >= 5) volPc = buf[4] & 0xFF;
                    continue;
                }
                if (buf[2] == 'X' && buf[3] == 'W') {
                    pideCodigo = false;
                    ultimaRespuesta = ahora;
                    ultimaEspera = ahora;
                    continue;
                }
                boolean opus = buf[2] == 'O';
                if ((buf[2] != 'A' && !opus) || n < 12) continue;

                int ch = buf[3] & 0xFF, r = leer32(buf, 4), seq = leer32(buf, 8);
                if (ch < 1 || ch > 2 || r < 8000 || r > 192000) continue;
                if (opus && (conOpus == null || r != 48000)) continue;
                ultimaRespuesta = ahora;
                ultimoAudio = ahora;

                int pedido = buferMs;
                if (pista == null || r != rate || ch != canales || opus != esOpus || pedido != buferPista) {
                    if (pista != null) pista.release();
                    if (dec != null) { dec.release(); dec = null; }
                    pista = crearPista(r, ch, pedido);
                    buferPista = pedido;
                    capacidad = pista.getBufferSizeInFrames();
                    buferRealMs = (int) (capacidad * 1000L / r);
                    excesoDesde = 0;
                    rate = r;
                    canales = ch;
                    escritos = 0;
                    haySeq = false;
                    esOpus = opus;
                    if (opus) dec = crearDecoder(r, ch);
                }

                int bytesFrame = canales * 2;
                /* Un paquete Opus trae 10 ms de audio. */
                int frames = opus ? r / 100 : (n - 12) / bytesFrame;
                if (haySeq) {
                    int dif = seq - seqEsperado;
                    if (dif < 0 && dif > -1000) continue;
                    if (dif > 1000) haySeq = false;
                }
                int cola = escritos - pista.getPlaybackHeadPosition();
                if (haySeq) {
                    int perdidos = seq - seqEsperado;
                    for (int k = 0; k < perdidos && k < 4 && cola + 2 * frames <= capacidad; k++) {
                        pista.write(silencio, 0, frames * bytesFrame);
                        escritos += frames;
                        cola += frames;
                    }
                }
                seqEsperado = seq + 1;
                haySeq = true;
                colaMs = (int) (cola * 1000L / rate);

                /* Latencia fija: si la cola queda por encima del objetivo un rato, se tira este
                   paquete para volver al objetivo. Así todos los móviles en el mismo modo suenan
                   con el mismo retraso, aunque el Wi-Fi haya acumulado audio de más. */
                boolean tirar = false;
                int modo = modoLatencia;
                if (modo > 0) {
                    int objetivo = modo == 1 ? capacidad / 2 : Math.max(rate / 50, 2 * frames);
                    if (objetivo > capacidad - frames) objetivo = capacidad - frames;
                    if (cola > objetivo + frames) {
                        if (excesoDesde == 0) excesoDesde = ahora;
                        tirar = ahora - excesoDesde >= (modo == 1 ? 200 : 50);
                    } else excesoDesde = 0;
                } else excesoDesde = 0;

                if (opus) {
                    if (tirar) {
                        decodificar(dec, buf, 12, n - 12, pista, 0, bytesFrame);
                        continue;
                    }
                    /* Se decodifica siempre para no romper el decoder; si la cola está llena, se descarta. */
                    escritos += decodificar(dec, buf, 12, n - 12, pista, capacidad - cola, bytesFrame);
                    continue;
                }
                if (tirar || cola + frames > capacidad) continue;
                int w = pista.write(buf, 12, frames * bytesFrame);
                if (w > 0) escritos += w / bytesFrame;
            }
        } catch (Exception e) {
            estado = getString(R.string.estado_error, e.getMessage() != null ? e.getMessage() : getString(R.string.error_desconocido));
        } finally {
            volPc = -1;
            buferRealMs = -1;
            colaMs = -1;
            if (s != null) {
                try {
                    s.send(new DatagramPacket(ADIOS, ADIOS.length, InetAddress.getByName(ip), PUERTO));
                } catch (Exception ignored) { }
                s.close();
            }
            if (pista != null) {
                try { pista.stop(); } catch (IllegalStateException ignored) { }
                pista.release();
            }
            if (dec != null) {
                try { dec.stop(); } catch (IllegalStateException ignored) { }
                dec.release();
            }
        }
    }
}
