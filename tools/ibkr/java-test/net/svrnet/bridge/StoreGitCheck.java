package net.svrnet.bridge;

import java.nio.charset.StandardCharsets;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * The bridge's store through libgit2 (Store, apps/eod_git) on a stand-in remote (tests/eod: eod_git_check --seed):
 * a file read, a missing one null, a folder listed; one file written; several written and one removed in one commit;
 * each read back. Run with EOD_GIT (the program), EOD_URL (the stand-in, file://) and ORDERS_DIR (the clone's folder).
 */
final class StoreGitCheck {
    static void check(boolean ok, Object why) {
        if (!ok) throw new AssertionError(String.valueOf(why));
    }

    static String text(byte[] b) {
        return b == null ? null : new String(b, StandardCharsets.UTF_8);
    }

    public static void main(String[] args) throws Exception {
        check("{\"a\":1}\n".equals(text(Store.get("orders/UK.json"))), "read: " + text(Store.get("orders/UK.json")));
        check(Store.get("orders/none.json") == null, "a missing file: null");
        check(Store.list("intraday/LSE/AAA").equals(List.of("2026-11.json")) && Store.list("nope").isEmpty(), Store.list("intraday/LSE/AAA"));
        Store.put("bridge/state.json", "{\"s\":1}".getBytes(StandardCharsets.UTF_8), "bridge state");
        Map<String, byte[]> many = new LinkedHashMap<>();
        for (int m = 1; m <= 12; m++) many.put(String.format("intraday/LSE/BBB/2025-%02d.json", m), ("{\"m\":" + m + "}").getBytes(StandardCharsets.UTF_8));
        many.put("orders/UK.json", null);
        Store.putAll(many, "UK 5-minute bars BBB (12 months)");
        Store.Read r = Store.read("bridge/state.json");
        check("{\"s\":1}".equals(text(r.body())) && !r.stale(), "written and read back");
        check(Store.list("intraday/LSE/BBB").size() == 12 && "{\"m\":7}".equals(text(Store.get("intraday/LSE/BBB/2025-07.json"))), Store.list("intraday/LSE/BBB"));
        check(Store.get("orders/UK.json") == null, "removed in the same commit");
        System.out.println("store through libgit2: read, missing, listed; one file and twelve months with a removal in one commit, read back; OK");
    }
}
