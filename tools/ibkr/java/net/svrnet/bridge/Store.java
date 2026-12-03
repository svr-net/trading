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

/** The private store (svr-net/eod) through GitHub's contents API with EOD_TOKEN, as bridge.py's store_get and store_put. */
final class Store {
    static final String TOKEN = Bridge.env("EOD_TOKEN", Bridge.env("EOD_READ_TOKEN", ""));
    static final String BASE = "https://api.github.com/repos/svr-net/eod/contents/";

    static HttpURLConnection open(String url, String accept, int seconds) throws IOException {
        HttpURLConnection c = (HttpURLConnection) new URL(url).openConnection();
        c.setConnectTimeout(20_000);
        c.setReadTimeout(seconds * 1000);
        c.setRequestProperty("Authorization", "Bearer " + TOKEN);
        c.setRequestProperty("Accept", accept);
        c.setRequestProperty("User-Agent", "ofm-bridge");
        return c;
    }

    /** A store read's outcome: the bytes (null: not in the store) and whether they are the cached copy GitHub could not refresh. */
    record Read(byte[] body, boolean stale, String note) { }

    static final java.util.concurrent.ConcurrentHashMap<String, Object> LOCKS = new java.util.concurrent.ConcurrentHashMap<>();
    static volatile String lastStale = "";

    static java.nio.file.Path cacheFile(String path) {
        return java.nio.file.Path.of(Book.CACHE, "store", path.replace("..", "_"));
    }

    /** One file of the store, or null when it is not there (through the disk cache: see read). */
    static byte[] get(String path) throws IOException {
        return read(path).body();
    }

    /**
     * One file of the store through a disk cache (ORDERS_DIR/store/<path>, with GitHub's ETag beside it): asked with
     * If-None-Match, an unchanged file is a 304 (no download, no rate limit) and the cached copy is used; a changed one
     * replaces it. When GitHub does not answer (a timeout, a 5xx, the NAS offline), the last good copy is used and the
     * read says so (stale); only with no copy at all does it fail. A 404 removes the copy (the file is gone).
     */
    static Read read(String path) throws IOException {
        final java.nio.file.Path file = cacheFile(path), tag = java.nio.file.Path.of(file + ".etag");
        synchronized (LOCKS.computeIfAbsent(path, k -> new Object())) {
            final boolean have = java.nio.file.Files.exists(file);
            int code;
            HttpURLConnection c;
            try {
                c = open(BASE + path, "application/vnd.github.raw", 60);
                c.setRequestProperty("Cache-Control", "no-cache");
                if (have && java.nio.file.Files.exists(tag)) c.setRequestProperty("If-None-Match", java.nio.file.Files.readString(tag).strip());
                code = c.getResponseCode();
            } catch (IOException e) {
                if (have) return stale(path, file, "GitHub not reachable (" + e.getClass().getSimpleName() + ")");
                throw e;
            }
            if (code == 304 && have) return new Read(java.nio.file.Files.readAllBytes(file), false, "");
            if (code == 404) {
                java.nio.file.Files.deleteIfExists(file);
                java.nio.file.Files.deleteIfExists(tag);
                return new Read(null, false, "");
            }
            if (code == 401 || code == 403) throw new Http(code);  // the token: never hidden behind a cached copy
            if (code != 200) {
                if (have) return stale(path, file, "GitHub answered " + code);
                throw new Http(code);
            }
            byte[] body;
            try (InputStream in = c.getInputStream()) {
                body = in.readAllBytes();
            } catch (IOException e) {
                if (have) return stale(path, file, "the download broke off (" + e.getClass().getSimpleName() + ")");
                throw e;
            }
            java.nio.file.Files.createDirectories(file.getParent());
            final java.nio.file.Path tmp = java.nio.file.Path.of(file + ".tmp");
            java.nio.file.Files.write(tmp, body);
            java.nio.file.Files.move(tmp, file, java.nio.file.StandardCopyOption.REPLACE_EXISTING, java.nio.file.StandardCopyOption.ATOMIC_MOVE);
            final String etag = c.getHeaderField("ETag");
            if (etag != null) java.nio.file.Files.writeString(tag, etag);
            else java.nio.file.Files.deleteIfExists(tag);
            return new Read(body, false, "");
        }
    }

    private static Read stale(String path, java.nio.file.Path file, String why) throws IOException {
        lastStale = path + ": " + why + " at " + java.time.ZonedDateTime.now().format(java.time.format.DateTimeFormatter.ofPattern("yyyy-MM-dd HH:mm z"));
        System.err.println("bridge: store " + path + ": " + why + "; the cached copy is used");
        return new Read(java.nio.file.Files.readAllBytes(file), true, why);
    }

    /**
     * Writes one file to the store. A large file (IBKR's daily bars: 6-12 MB) takes minutes to upload from the NAS: up to 10 minutes, and a
     * timeout or a conflict (the file changed meanwhile) is tried again with the file's newest sha (18 Nov).
     */
    static void put(String path, byte[] data, String message) throws IOException {
        String content = Base64.getEncoder().encodeToString(data);
        IOException last = null;
        for (int attempt = 0; attempt < 3; attempt++) {
            try {
                String sha = null;
                HttpURLConnection g = open(BASE + path, "application/vnd.github+json", 60);
                int gc = g.getResponseCode();
                if (gc == 200) {
                    try (InputStream in = g.getInputStream()) {
                        Object s = JsonParse.object(new String(in.readAllBytes(), StandardCharsets.UTF_8)).get("sha");
                        sha = s == null ? null : s.toString();
                    }
                } else if (gc != 404) {
                    throw new Http(gc, why(g));
                }
                Map<String, Object> body = new LinkedHashMap<>();
                body.put("message", message);
                body.put("content", content);
                if (sha != null) body.put("sha", sha);
                HttpURLConnection p = open(BASE + path, "application/vnd.github+json", Math.max(60, 60 + content.length() / 25000));
                p.setRequestMethod("PUT");
                p.setDoOutput(true);
                p.setRequestProperty("Content-Type", "application/json");
                byte[] bytes = Json.write(body).getBytes(StandardCharsets.UTF_8);
                p.setFixedLengthStreamingMode(bytes.length);  // streamed as written, not held whole a second time (12 MB of bars)
                try (OutputStream o = p.getOutputStream()) {
                    o.write(bytes);
                }
                int pc = p.getResponseCode();
                if (pc == 200 || pc == 201) return;
                throw new Http(pc, why(p));
            } catch (Http e) {
                // 401 too (23-24 Nov: the bars' uploads refused with 401 while every read with the same token worked):
                // once more after the wait, with GitHub's reason in the summary when it stays refused
                if (!(e.code == 401 || e.code == 409 || e.code == 422 || e.code >= 500) || attempt == 2) throw e;
                last = e;
            } catch (IOException e) {
                if (attempt == 2) throw e;
                last = e;
            }
            Recordings.sleep(10 * (attempt + 1));
        }
        throw last;
    }

    static final String REPO = "https://api.github.com/repos/svr-net/eod/";

    private static final java.net.http.HttpClient HTTP = java.net.http.HttpClient.newBuilder().connectTimeout(java.time.Duration.ofSeconds(20)).build();

    private static Map<String, Object> call(String method, String url, Object body) throws IOException {
        java.net.http.HttpRequest.Builder b = java.net.http.HttpRequest.newBuilder(java.net.URI.create(url)).timeout(java.time.Duration.ofSeconds(120))
                .header("Authorization", "Bearer " + TOKEN).header("Accept", "application/vnd.github+json").header("User-Agent", "ofm-bridge");
        if (body == null) b.GET();
        else b.header("Content-Type", "application/json").method(method, java.net.http.HttpRequest.BodyPublishers.ofString(Json.write(body)));
        java.net.http.HttpResponse<String> r;
        try {
            r = HTTP.send(b.build(), java.net.http.HttpResponse.BodyHandlers.ofString());
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            throw new IOException("interrupted");
        }
        if (r.statusCode() < 200 || r.statusCode() >= 300) throw new Http(r.statusCode(), r.body().length() > 200 ? r.body().substring(0, 200) : r.body());
        return JsonParse.object(r.body());
    }

    /**
     * Several files written in one commit (GitHub's git data API: one tree on the branch's head, one commit, the branch
     * moved to it; never forced): a share's months of 5-minute bars in one commit instead of one each (3 Dec: one
     * commit a month made the backfill 14 shares an hour). Another commit first (a 422, not a fast-forward): made
     * again on the new head, up to 4 times.
     */
    @SuppressWarnings("unchecked")
    static void putAll(Map<String, byte[]> files, String message) throws IOException {
        if (files.isEmpty()) return;
        IOException last = null;
        for (int attempt = 0; attempt < 4; attempt++) {
            try {
                Map<String, Object> ref = call("GET", REPO + "git/ref/heads/main", null);
                String head = String.valueOf(((Map<String, Object>) ref.get("object")).get("sha"));
                String baseTree = String.valueOf(((Map<String, Object>) call("GET", REPO + "git/commits/" + head, null).get("tree")).get("sha"));
                java.util.List<Object> tree = new java.util.ArrayList<>();
                for (Map.Entry<String, byte[]> e : files.entrySet()) {
                    Map<String, Object> t = new LinkedHashMap<>();
                    t.put("path", e.getKey());
                    t.put("mode", "100644");
                    t.put("type", "blob");
                    t.put("content", new String(e.getValue(), StandardCharsets.UTF_8));
                    tree.add(t);
                }
                Map<String, Object> tb = new LinkedHashMap<>();
                tb.put("base_tree", baseTree);
                tb.put("tree", tree);
                String newTree = String.valueOf(call("POST", REPO + "git/trees", tb).get("sha"));
                Map<String, Object> cb = new LinkedHashMap<>();
                cb.put("message", message);
                cb.put("tree", newTree);
                cb.put("parents", java.util.List.of(head));
                String commit = String.valueOf(call("POST", REPO + "git/commits", cb).get("sha"));
                Map<String, Object> rb = new LinkedHashMap<>();
                rb.put("sha", commit);
                rb.put("force", false);
                call("PATCH", REPO + "git/refs/heads/main", rb);
                return;
            } catch (Http e) {
                if (!(e.code == 401 || e.code == 409 || e.code == 422 || e.code >= 500) || attempt == 3) throw e;
                last = e;
            } catch (IOException e) {
                if (attempt == 3) throw e;
                last = e;
            }
            Recordings.sleep(2 + 3 * attempt);
        }
        throw last;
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

    /** The names in a store folder (empty when it is not there). */
    static java.util.List<String> list(String dir) throws IOException {
        HttpURLConnection c = open(BASE + dir, "application/vnd.github+json", 60);
        int code = c.getResponseCode();
        if (code == 404) return java.util.List.of();
        if (code != 200) throw new Http(code, why(c));
        java.util.List<String> out = new java.util.ArrayList<>();
        try (InputStream in = c.getInputStream()) {
            Object j = JsonParse.parse(new String(in.readAllBytes(), StandardCharsets.UTF_8));
            if (j instanceof java.util.List<?> l)
                for (Object x : l) if (x instanceof Map<?, ?> m && m.get("name") != null) out.add(String.valueOf(m.get("name")));
        }
        java.util.Collections.sort(out);
        return out;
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
