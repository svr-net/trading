package net.svrnet.bridge;

import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.time.LocalDateTime;
import java.time.ZoneId;
import java.util.ArrayList;
import java.util.List;
import java.util.Map;

/**
 * The live PSAR book (Psar) on the stand-in IBKR (FakeBroker) with the real engine (ofm_intraday --live, PSAR_BIN):
 * a plan (java-test/psar: three US shares' state on 30 Nov 2026, every cell worth buying, two slots) and 1 Dec's
 * 5-minute bars. The SAR turns up at the first bar: two bought at the market, the third not (no slot); once filled
 * each has its GTC stop; the stops follow the SAR each check (moved in place, ids kept); a stop's sale ends the
 * position and the share is not bought again that day.
 */
final class PsarCheck {
    static void check(boolean ok, Object why) {
        if (!ok) throw new AssertionError(String.valueOf(why));
    }

    static Path fixtures() {
        for (String d : List.of("/src/check/psar", "tools/ibkr/java-test/psar", "java-test/psar")) if (Files.isDirectory(Path.of(d))) return Path.of(d);
        throw new AssertionError("no java-test/psar");
    }

    @SuppressWarnings("unchecked")
    public static void main(String[] args) throws Exception {
        Path fx = fixtures(), dir = Files.createTempDirectory("psar-check");
        ZoneId ny = ZoneId.of("America/New_York");
        FakeBroker fb = new FakeBroker();
        Map<String, Object> bars = JsonParse.object(Files.readString(fx.resolve("bars-US.json"), StandardCharsets.UTF_8));
        for (Map.Entry<String, Object> e : bars.entrySet()) {
            List<double[]> rows = new ArrayList<>();
            for (Object o : (List<Object>) e.getValue()) {
                List<Object> r = (List<Object>) o;
                long t = LocalDateTime.parse("2026-12-01T" + r.get(0)).atZone(ny).toEpochSecond();
                rows.add(new double[] {Holds.num(r.get(1)), Holds.num(r.get(2)), Holds.num(r.get(3)), Holds.num(r.get(4)), Holds.num(r.get(5)), t});
            }
            fb.dayBars.put(e.getKey(), rows);
        }
        long open = LocalDateTime.parse("2026-12-01T09:30").atZone(ny).toEpochSecond();
        Path state = dir.resolve("holds-USP.json"), plan = fx.resolve("plan-US.json");
        Psar.Engine engine = Psar.program(dir);
        // 09:35:30, the first bar finished: the SAR turned up at it
        Psar p1 = new Psar(fb, "US", "2026-12-01", open + 330, state, plan, engine);
        String s1 = p1.run();
        List<FakeBroker.T> buys = fb.where(t -> t.order.action().equals("BUY"));
        check(buys.size() == 2 && buys.stream().allMatch(t -> t.order.type().equals("MKT") && t.order.ref().equals("ofm-USP-2026-12-01")), s1);
        check(fb.find("CCC", "BUY") == null, "a third buy with two slots: " + s1);
        System.out.println(s1);
        for (FakeBroker.T t : buys) fb.fill(t, t.order.qty(), fb.dayBars.get(t.share.symbol()).get(1)[0]);
        // 09:40:30: the buys filled, their stops placed
        String s2 = new Psar(fb, "US", "2026-12-01", open + 630, state, plan, engine).run();
        List<FakeBroker.T> stops = fb.where(t -> t.order.type().equals("STP"));
        check(stops.size() == 2 && stops.stream().allMatch(t -> t.order.action().equals("SELL") && t.order.tif().equals("GTC")
                && t.order.ref().equals("ofm-USPS-" + t.share.symbol()) && t.order.aux() > 0 && t.order.aux() < fb.dayBars.get(t.share.symbol()).get(1)[3]), s2);
        System.out.println(s2);
        // 09:45:30 to 10:00:30: the stops follow the SAR, in place
        for (int k = 3; k <= 6; k++) System.out.println(new Psar(fb, "US", "2026-12-01", open + 300L * k + 30, state, plan, engine).run());
        check(fb.where(t -> t.order.type().equals("STP")).size() == 2, "stops placed again instead of moved");
        check(!fb.modified.isEmpty(), "no stop moved");
        // AAA's stop sells it: the position ends; not bought again today
        FakeBroker.T aaa = fb.where(t -> t.order.type().equals("STP") && t.share.symbol().equals("AAA")).get(0);
        fb.fill(aaa, aaa.order.qty(), aaa.order.aux());
        String s7 = new Psar(fb, "US", "2026-12-01", open + 300L * 7 + 30, state, plan, engine).run();
        Map<String, Object> st = JsonParse.object(Files.readString(state, StandardCharsets.UTF_8));
        check(s7.contains("AAA: sold by its stop") && ((Map<String, Object>) st.get("sold")).containsKey("AAA")
                && !((Map<String, Object>) st.get("positions")).containsKey("AAA") && ((Map<String, Object>) st.get("positions")).containsKey("BBB"), s7);
        check(fb.where(t -> t.order.action().equals("BUY") && t.share.symbol().equals("AAA")).size() == 1, "AAA bought again the day its stop sold it");
        check(Holds.num(((Map<String, Object>) ((Map<String, Object>) st.get("positions")).get("BBB")).get("applied")) == 7, st);
        System.out.println(s7);
        System.out.println("PSAR book: bought at the turn up within its slots, a GTC stop once filled, moved with the SAR each check, sold by it and not bought again that day; OK");
    }
}
