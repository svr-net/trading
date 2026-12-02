package net.svrnet.bridge;

import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.time.ZoneId;
import java.util.ArrayList;
import java.util.Comparator;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;

/**
 * The live PSAR book, every 5 minutes through the session: the backtest's own kernels decide (ofm_intraday --live, the
 * engine's fused kernels, include/intraday/psar.hpp); this class only fetches the bars and places the orders.
 *
 * Each check: the buys of the last check that filled become positions, each with its stop at IBKR (a GTC stop, its
 * reference ofm-<M>PS-<ticker>); a position IBKR no longer holds was sold by its stop (not bought again that day).
 * The day's 5-minute bars are fetched for the positions first, then for the shares whose SAR is nearest to turning
 * up (the engine's "near"), at most PSAR_FETCH a check (IBKR's pacing, shared with the other fetches). The engine
 * carries the night's plan (psar/<M>.json in the store, made each evening from the stored bars) over the day's
 * finished bars: each position's stop for the next bar, moved in place at IBKR (its id kept); and the buys, the shares
 * whose SAR turned up at the latest bar, worth their round trip, as many as free slots: bought at the market at once
 * (the next bar's open), reference ofm-<M>P-<day>. Nothing else sells: no take-profit, no close, no time limit.
 *
 * Its state (holds-<M>P.json, mirrored to the store): the positions and the working buys, each with its SAR (level,
 * extreme, acceleration, step), its offset and the day's bars it has taken; the shares sold today.
 */
final class Psar {
    /** The engine's step: the plan and the check's input in, its answer out. */
    interface Engine {
        Map<String, Object> step(Path plan, Map<String, Object> in) throws IOException;
    }

    static final int FETCH = Integer.parseInt(Bridge.env("PSAR_FETCH", "40"));
    static final String BIN = Bridge.env("PSAR_BIN", "/app/ofm_intraday");
    /** The regular sessions (local time): the 5-minute bars' day. */
    static final Map<String, String[]> SESSION = Map.of("UK", new String[] {"08:00", "16:30"}, "US", new String[] {"09:30", "16:00"});

    /** The engine as a program (the bridge image's /app/ofm_intraday). */
    static Engine program(Path work) {
        return (plan, in) -> {
            Files.createDirectories(work);
            Path i = work.resolve("psar-in.json"), o = work.resolve("psar-out.json");
            Files.writeString(i, Json.write(in), StandardCharsets.UTF_8);
            Files.deleteIfExists(o);
            Process p = new ProcessBuilder(BIN, "--live", plan.toString(), "--in", i.toString(), "--out", o.toString()).redirectErrorStream(true).start();
            String said = new String(p.getInputStream().readAllBytes(), StandardCharsets.UTF_8).trim();
            try {
                if (p.waitFor() != 0 || !Files.exists(o)) throw new IOException("the engine failed: " + said);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                throw new IOException("interrupted");
            }
            return JsonParse.object(Files.readString(o, StandardCharsets.UTF_8));
        };
    }

    private final Broker ib;
    private final String market, day;
    private final Path statePath, planPath;
    private final Engine engine;
    private final ZoneId zone;
    private final long now;  // epoch seconds
    private final Map<String, Object> st;
    private final List<String> lines = new ArrayList<>();

    Psar(Broker ib, String market, String day, long now, Path statePath, Path planPath, Engine engine) throws IOException {
        this.ib = ib;
        this.market = market;
        this.day = day;
        this.now = now;
        this.statePath = statePath;
        this.planPath = planPath;
        this.engine = engine;
        this.zone = ZoneId.of(Auto.ZONE.get(market));
        Map<String, Object> s = Files.exists(statePath) ? JsonParse.object(Files.readString(statePath, StandardCharsets.UTF_8)) : new LinkedHashMap<>();
        for (String k : List.of("positions", "pending", "sold", "near")) s.putIfAbsent(k, new LinkedHashMap<>());
        this.st = s;
    }

    List<String> lines() {
        return lines;
    }

    @SuppressWarnings("unchecked")
    private Map<String, Object> map(String k) {
        return (Map<String, Object>) st.get(k);
    }

    @SuppressWarnings("unchecked")
    private static Map<String, Object> asMap(Object v) {
        return v instanceof Map ? (Map<String, Object>) v : new LinkedHashMap<>();
    }

    private static double num(Object v) {
        return Holds.num(v);
    }

    private String sym(String ticker) {
        return Holds.ibSymbol(ticker, market);
    }

    private String stopRef(String ticker) {
        return "ofm-" + market + "PS-" + ticker;
    }

    private Broker.Share share(String ticker) {
        Broker.Share s = Holds.shareOf(ticker, market);
        return s == null ? null : ib.qualify(s);
    }

    /** The stop's price on the share's ticks, never above the engine's level. */
    private double tickDown(Broker.Share s, double level) {
        Broker.Ticks t = ib.ticks(s);
        return Holds.roundTo(level, t.at(level), "down");
    }

    private void placeStop(String t, Map<String, Object> pos) {
        Broker.Share c = share(t);
        Broker.Share x = c == null ? null : ib.exitShare(c);
        if (x == null) {
            lines.add(t + ": NO STOP (not found at IBKR)");
            return;
        }
        double lv = tickDown(x, num(pos.get("stop")));
        int id = ib.place(x, Broker.NewOrder.of("SELL", "STP", num(pos.get("qty")), 0, lv, stopRef(t), "GTC"));
        pos.put("stopId", id);
        lines.add(t + ": stop at " + Holds.g(lv) + " (" + (long) num(pos.get("qty")) + ")");
    }

    /** The check. Its summary line. */
    @SuppressWarnings("unchecked")
    String run() throws IOException {
        if (!day.equals(st.get("day"))) {  // a new day: the positions' SARs go on from the night's last bar
            for (String k : List.of("positions", "pending")) for (Object v : map(k).values()) asMap(v).put("applied", 0);
            map("sold").clear();
            st.put("day", day);
        }
        Map<String, Double> held = new LinkedHashMap<>();
        for (Broker.Position p : ib.positions()) if (p.qty() > 0) held.merge(p.share().symbol(), p.qty(), Double::sum);
        Map<Integer, Broker.Ord> working = new LinkedHashMap<>();
        for (Broker.Ord o : ib.openOrders()) if (!o.dead()) working.put(o.orderId(), o);
        // the buys: filled (a position, its stop placed), still working, or gone
        for (String t : new ArrayList<>(map("pending").keySet())) {
            Map<String, Object> b = asMap(map("pending").get(t));
            double q = held.getOrDefault(sym(t), 0.0);
            boolean live = working.containsKey((int) num(b.get("orderId")));
            if (q > 0 && !live) {
                map("pending").remove(t);
                b.put("qty", q);
                b.remove("orderId");
                map("positions").put(t, b);
                lines.add(t + ": bought (" + (long) q + ")");
                placeStop(t, b);
            } else if (!live && q <= 0) {
                map("pending").remove(t);
                lines.add(t + ": its buy did not fill");
            }
        }
        // the positions: still held (the stop working), or sold by the stop
        for (String t : new ArrayList<>(map("positions").keySet())) {
            Map<String, Object> pos = asMap(map("positions").get(t));
            if (held.getOrDefault(sym(t), 0.0) > 0) continue;
            for (Broker.Ord o : working.values()) if (stopRef(t).equals(o.ref())) ib.cancel(o.orderId());
            map("positions").remove(t);
            map("sold").put(t, day);
            lines.add(t + ": sold by its stop");
        }
        if (!Files.exists(planPath)) {
            save();
            return market + " PSAR: no plan yet; " + map("positions").size() + " held";
        }
        Map<String, Object> near = map("near");
        if (near.isEmpty()) {  // the day's first check: how near each share is, from the night's plan
            Map<String, Object> in0 = new LinkedHashMap<>();
            in0.put("day", day);
            Object n0 = engine.step(planPath, in0).get("near");
            if (n0 instanceof Map) near.putAll((Map<String, Object>) n0);
        }
        // the bars: the positions and the working buys first, then the shares nearest a turn up
        Set<String> fetch = new LinkedHashSet<>(map("positions").keySet());
        fetch.addAll(map("pending").keySet());
        List<String> rest = new ArrayList<>();
        for (String t : near.keySet()) if (!fetch.contains(t)) rest.add(t);
        rest.sort(Comparator.comparingDouble(t -> num(near.get(t))));
        for (String t : rest) {
            if (fetch.size() >= Math.max(FETCH, map("positions").size() + map("pending").size())) break;
            fetch.add(t);
        }
        long latest = (now / 300) * 300 - 300;  // the latest finished bar's start
        String[] ses = SESSION.get(market);
        long open = java.time.LocalDate.parse(day).atTime(java.time.LocalTime.parse(ses[0])).atZone(zone).toEpochSecond();
        boolean atOpen = now >= open && now < open + 300;  // no bar finished yet: a turn at the night's last bar is bought now
        Map<String, Object> bars = new LinkedHashMap<>();
        List<Object> buyable = new ArrayList<>();
        for (String t : fetch) {
            Broker.Share c = share(t);
            if (c == null) continue;
            List<Object> done = new ArrayList<>();
            double last = -1;
            for (double[] b : ib.dayBars5(c, day, zone)) {
                if (b[5] + 300 > now) continue;  // still forming
                done.add(List.of(b[0], b[1], b[2], b[3], b[4]));
                last = b[5];
            }
            bars.put(t, done);
            boolean fresh = done.isEmpty() ? atOpen : last == latest;
            if (fresh && !map("positions").containsKey(t) && !map("pending").containsKey(t) && !map("sold").containsKey(t)) buyable.add(t);
        }
        Map<String, Object> positions = new LinkedHashMap<>(map("positions"));
        positions.putAll(map("pending"));
        Map<String, Object> in = new LinkedHashMap<>();
        in.put("day", day);
        in.put("bars", bars);
        in.put("positions", positions);
        in.put("held", positions.size());
        in.put("buyable", buyable);
        Map<String, Object> out = engine.step(planPath, in);
        if (out.get("near") instanceof Map) {
            near.clear();
            near.putAll((Map<String, Object>) out.get("near"));
        }
        // each position's SAR carried over the new bars, its stop moved to the next bar's level (the stops just placed included)
        working.clear();
        for (Broker.Ord o : ib.openOrders()) if (!o.dead()) working.put(o.orderId(), o);
        Map<String, Object> next = asMap(out.get("positions"));
        for (String k : List.of("positions", "pending"))
            for (Map.Entry<String, Object> e : map(k).entrySet()) {
                Map<String, Object> n = asMap(next.get(e.getKey()));
                if (n.isEmpty() || !bars.containsKey(e.getKey())) continue;  // not fetched this time: as it was
                Map<String, Object> pos = asMap(e.getValue());
                for (String f : List.of("sar", "ep", "af", "applied", "stop")) pos.put(f, n.get(f));
                if (!k.equals("positions")) continue;
                Broker.Ord stop = null;
                for (Broker.Ord o : working.values()) if (stopRef(e.getKey()).equals(o.ref())) stop = o;
                if (stop == null) {
                    lines.add(e.getKey() + ": its stop was not working");
                    placeStop(e.getKey(), pos);
                    continue;
                }
                Broker.Share x = ib.exitShare(stop.share());
                double lv = tickDown(x != null ? x : stop.share(), num(pos.get("stop")));
                if (Math.abs(lv - stop.aux()) > 1e-9 && ib.modify(stop, 0, lv)) lines.add(e.getKey() + ": stop " + Holds.g(stop.aux()) + " -> " + Holds.g(lv));
            }
        // the buys: at the market now (the next bar's open), each with its SAR for the stop once filled
        for (Object o : out.get("buys") instanceof List ? (List<Object>) out.get("buys") : List.of()) {
            Map<String, Object> b = asMap(o);
            String t = String.valueOf(b.get("ticker"));
            Broker.Share c = share(t);
            if (c == null) {
                lines.add(t + ": not found at IBKR");
                continue;
            }
            int id = ib.place(c, Broker.NewOrder.of("BUY", "MKT", num(b.get("qty")), 0, 0, "ofm-" + market + "P-" + day, "DAY"));
            Map<String, Object> p = new LinkedHashMap<>();
            p.put("orderId", id);
            p.put("bought", day);
            for (String f : List.of("qty", "sar", "ep", "af", "step", "off", "applied", "stop", "value", "period")) p.put(f, b.get(f));
            lines.add(t + ": bought at the market (" + (long) num(b.get("qty")) + ", the SAR " + Holds.g(num(b.get("period"))) + " turned up; worth "
                    + Holds.g(100 * num(b.get("value"))) + "% after costs)");
            if (ib.fate(id, 20).fate().equals("filled")) {  // its stop at once: the stop covers the buy's own bar
                p.remove("orderId");
                map("positions").put(t, p);
                placeStop(t, p);
            } else {
                map("pending").put(t, p);
            }
        }
        save();
        return market + " PSAR: " + map("positions").size() + " held, " + map("pending").size() + " buying; " + bars.size() + " shares checked"
                + (lines.isEmpty() ? "" : ": " + String.join("; ", lines));
    }

    void save() throws IOException {
        Files.createDirectories(statePath.toAbsolutePath().getParent());
        Path tmp = Path.of(statePath + ".tmp");
        Files.writeString(tmp, Json.write(st), StandardCharsets.UTF_8);
        Files.move(tmp, statePath, StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.ATOMIC_MOVE);
    }
}
