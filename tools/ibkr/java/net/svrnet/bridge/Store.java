package net.svrnet.bridge;

import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.util.Base64;
import java.util.LinkedHashMap;
import java.util.Map;

/** The private store (svr-net/eod): read and written through libgit2 (apps/eod_git), EOD_TOKEN its password; GitHub's API only for the token's check. */
final class Store {
    static final String TOKEN = Bridge.env("EOD_TOKEN", Bridge.env("EOD_READ_TOKEN", ""));

    static HttpURLConnection open(String url, String accept, int seconds) throws IOException {
        HttpURLConnection c = (HttpURLConnection) new URL(url).openConnection();
        c.setConnectTimeout(20_000);
        c.setReadTimeout(seconds * 1000);
        c.setRequestProperty("Authorization", "Bearer " + TOKEN);
        c.setRequestProperty("Accept", accept);
        c.setRequestProperty("User-Agent", "ofm-bridge");
        return c;
    }

    /** A store read's outcome: the bytes (null: not in the store) and whether they are the clone's copy GitHub could not refresh. */
    record Read(byte[] body, boolean stale, String note) { }

    static volatile String lastStale = "";

    // --- the store through libgit2 (apps/eod_git: a bare clone in the cache, fetched when a read finds it older than
    // EOD_FRESH seconds; a write one commit, pushed): no file through GitHub's API, no rate limit
    static final String GIT = Bridge.env("EOD_GIT", "/usr/local/bin/eod_git");
    static final String CLONE = Bridge.env("EOD_CLONE", java.nio.file.Path.of(Book.CACHE, "eod.git").toString());  // the gateway workflow: kept between runs
    static final String FRESH = Bridge.env("EOD_FRESH", "30");
    static final String URL = Bridge.env("EOD_URL", "https://github.com/svr-net/eod.git");

    record Ran(int code, byte[] out, String err) { }

    private static Ran git(byte[] input, String... args) throws IOException {
        java.util.List<String> cmd = new java.util.ArrayList<>(java.util.List.of(GIT, "--dir", CLONE, "--url", URL, "--fresh", FRESH));
        cmd.addAll(java.util.List.of(args));
        Process p = new ProcessBuilder(cmd).start();
        java.util.concurrent.CompletableFuture<byte[]> err = java.util.concurrent.CompletableFuture.supplyAsync(() -> {
            try (InputStream e = p.getErrorStream()) {
                return e.readAllBytes();
            } catch (IOException x) {
                return new byte[0];
            }
        });
        try (OutputStream o = p.getOutputStream()) {
            if (input != null) o.write(input);
        }
        byte[] out;
        try (InputStream in = p.getInputStream()) {
            out = in.readAllBytes();
        }
        try {
            int code = p.waitFor();
            return new Ran(code, out, new String(err.get(), StandardCharsets.UTF_8).trim());
        } catch (InterruptedException | java.util.concurrent.ExecutionException e) {
            Thread.currentThread().interrupt();
            throw new IOException("eod_git interrupted");
        }
    }

    /** One file of the store, or null when it is not there. */
    static byte[] get(String path) throws IOException {
        return read(path).body();
    }

    /**
     * One file of the store, from the clone (fetched first when older than EOD_FRESH seconds). When GitHub does not
     * answer the fetch, the clone's copy is used and the read says so (stale).
     */
    static Read read(String path) throws IOException {
        Ran r = git(null, "get", path);
        if (r.code() == 0) return new Read(r.out(), false, "");
        if (r.code() == 3) return new Read(null, false, "");
        if (r.code() == 10) {
            String why = r.err().replaceFirst("^stale: ", "");
            lastStale = path + ": " + why + " at " + java.time.ZonedDateTime.now().format(java.time.format.DateTimeFormatter.ofPattern("yyyy-MM-dd HH:mm z"));
            System.err.println("bridge: store " + path + ": " + why + "; the clone's copy is used");
            return new Read(r.out(), true, why);
        }
        throw new IOException("store " + path + ": " + r.err());
    }

    /** Writes one file to the store (one commit). */
    static void put(String path, byte[] data, String message) throws IOException {
        Map<String, byte[]> one = new LinkedHashMap<>();
        one.put(path, data);
        putAll(one, message);
    }

    /**
     * Several files written in one commit (null: the file removed), pushed; another push first: made again on top of
     * it (eod_git). A share's months of 5-minute bars are one commit, not one each (3 Dec: one commit a month, through
     * GitHub's API, made the backfill 14 shares an hour).
     */
    static void putAll(Map<String, byte[]> files, String message) throws IOException {
        if (files.isEmpty()) return;
        java.nio.file.Path tmp = java.nio.file.Files.createTempDirectory(java.nio.file.Path.of(Book.CACHE), "eod-put-");
        try {
            StringBuilder manifest = new StringBuilder();
            int k = 0;
            for (Map.Entry<String, byte[]> e : files.entrySet()) {
                if (e.getValue() == null) {
                    manifest.append(e.getKey()).append("\t-\n");
                    continue;
                }
                java.nio.file.Path f = tmp.resolve(String.valueOf(k++));
                java.nio.file.Files.write(f, e.getValue());
                manifest.append(e.getKey()).append('\t').append(f).append('\n');
            }
            Ran r = git(manifest.toString().getBytes(StandardCharsets.UTF_8), "put", "--message", message);
            if (r.code() != 0) throw new IOException("store: " + r.err());
        } finally {
            try (java.util.stream.Stream<java.nio.file.Path> w = java.nio.file.Files.walk(tmp)) {
                w.sorted(java.util.Comparator.reverseOrder()).forEach(x -> x.toFile().delete());
            }
        }
    }

    /** The names in a store folder (empty when it is not there). */
    static java.util.List<String> list(String dir) throws IOException {
        Ran r = git(null, "ls", dir);
        if (r.code() != 0 && r.code() != 10) throw new IOException("store " + dir + ": " + r.err());
        java.util.List<String> out = new java.util.ArrayList<>();
        for (String l : new String(r.out(), StandardCharsets.UTF_8).split("\n")) if (!l.isBlank()) out.add(l.strip());
        return out;
    }

    /** Whether the token reads svr-net/eod and may write it: true, false (no push), or an error's note. */
    static Object canPush() throws IOException {
        HttpURLConnection c = open("https://api.github.com/repos/svr-net/eod", "application/vnd.github+json", 15);
        int code = c.getResponseCode();
        if (code != 200) throw new Http(code);
        try (InputStream in = c.getInputStream()) {
            Object perms = JsonParse.object(new String(in.readAllBytes(), StandardCharsets.UTF_8)).get("permissions");
            return perms instanceof Map && Boolean.TRUE.equals(((Map<?, ?>) perms).get("push"));
        }
    }

    /**
     * IBKR's daily bars of a market in the store: one file a month (ibkr/MARKET/daily/yyyy-mm.csv, each with the
     * header), so an upload is a month's few hundred kB, not the whole 6-12 MB file GitHub refused with 401 (23-28 Nov);
     * only the months whose rows changed are written. rows: the header first, then the rows (date first), in order.
     */
    static int putDailyByMonth(String market, java.util.List<String[]> rows, String message) throws IOException {
        int wrote = 0;
        for (Map.Entry<String, byte[]> e : byMonth(rows).entrySet()) {
            String path = "ibkr/" + market + "/daily/" + e.getKey() + ".csv";
            byte[] was = get(path);
            if (was != null && java.util.Arrays.equals(was, e.getValue())) continue;
            put(path, e.getValue(), message + " " + e.getKey());
            wrote++;
        }
        return wrote;
    }

    /** The rows (the header first) split by month (yyyy-mm, from the date's first 7 characters): each month's file, the header first. */
    static java.util.TreeMap<String, byte[]> byMonth(java.util.List<String[]> rows) {
        java.util.TreeMap<String, StringBuilder> m = new java.util.TreeMap<>();
        java.util.TreeMap<String, byte[]> out = new java.util.TreeMap<>();
        if (rows.size() < 2) return out;
        String head = Csv.line(rows.get(0));
        for (String[] r : rows.subList(1, rows.size())) {
            if (r.length == 0 || r[0].length() < 7) continue;
            m.computeIfAbsent(r[0].substring(0, 7), k -> new StringBuilder(head).append("\r\n")).append(Csv.line(r)).append("\r\n");
        }
        for (Map.Entry<String, StringBuilder> e : m.entrySet()) out.put(e.getKey(), e.getValue().toString().getBytes(StandardCharsets.UTF_8));
        return out;
    }

    /** Month files back into one CSV: the first one whole, the others without their header line. */
    static byte[] join(java.util.List<byte[]> months) {
        java.io.ByteArrayOutputStream out = new java.io.ByteArrayOutputStream();
        boolean first = true;
        for (byte[] b : months) {
            if (b == null) continue;
            String t = new String(b, StandardCharsets.UTF_8);
            int nl = t.indexOf('\n');
            out.writeBytes((first || nl < 0 ? t : t.substring(nl + 1)).getBytes(StandardCharsets.UTF_8));
            first = false;
        }
        return out.size() > 0 ? out.toByteArray() : null;
    }

    /** A market's IBKR daily bars from the store as one CSV: its months put together, else the older single file (null: none). */
    static byte[] getDaily(String market) throws IOException {
        java.util.List<String> names = list("ibkr/" + market + "/daily");
        if (names.isEmpty()) return get("ibkr/" + market + "/daily.csv");
        java.util.List<byte[]> months = new java.util.ArrayList<>();
        for (String n : names) if (n.endsWith(".csv")) months.add(get("ibkr/" + market + "/daily/" + n));
        return join(months);
    }

    static final class Http extends IOException {
        final int code;

        Http(int code) {
            super("HTTP Error " + code);
            this.code = code;
        }

        Http(int code, String why) {
            super("HTTP Error " + code + (why == null || why.isEmpty() ? "" : ": " + why));
            this.code = code;
        }
    }

    /** GitHub's reason with an error (its JSON "message", a few words), for the step's summary. */
    static String why(HttpURLConnection c) {
        try (InputStream e = c.getErrorStream()) {
            if (e == null) return "";
            String b = new String(e.readAllBytes(), StandardCharsets.UTF_8);
            Object m = JsonParse.object(b).get("message");
            String s = m == null ? b : m.toString();
            return s.length() > 120 ? s.substring(0, 120) : s;
        } catch (IOException | RuntimeException x) {
            return "";
        }
    }

    private Store() {
    }
}
