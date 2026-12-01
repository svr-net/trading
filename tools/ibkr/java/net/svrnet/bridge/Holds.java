package net.svrnet.bridge;

import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.time.Clock;
import java.time.LocalDate;
import java.time.ZoneId;
import java.time.ZoneOffset;
import java.time.ZonedDateTime;
import java.time.format.DateTimeFormatter;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;

/**
 * The multi-day book (submit.py --holds place|protect|close, ported line by line): its own orders (orderRef
 * ofm-<MARKET>H-<date>) and its positions kept in the hold-state file (the bridge's history folder).
 *   place    the positions no longer held are dropped (sold); the daily update sells what the model no longer holds
 *            and moves the others' stops; each order for a share not held is placed (a limit buy at its limit, or in
 *            the opening auction only: entry "open", good till a few minutes after the open)
 *   protect  a buy-back filled since the last run: a position again with its own stop and buy-back at once
 *   close    today's fills become positions; today's unfilled buys are cancelled; each position is offered in the
 *            closing auction (its last day at any price; before that at or above its exit level), its stop kept
 * A stop: a good-till-cancelled stop sell at IBKR (orderRef ofm-<MARKET>S-...), with its buy-back coupled to it as a
 * child (a buy stop-limit, or a trailing one), moved each morning to the day's level.
 */
final class Holds {
    static final Map<String, String[]> VENUE = Map.of("UK", new String[] {"LSE", "GBP"}, "US", new String[] {"SMART", "USD"},
            "APAC", new String[] {"ASX", "AUD"}, "EU", new String[] {"SBF", "EUR"}, "INDEX", new String[] {"IBIS", "EUR"});
    static final Map<String, String[]> EXCHANGE = Map.ofEntries(
            Map.entry("AMEX", new String[] {"SMART", "USD"}), Map.entry("ARCA", new String[] {"SMART", "USD"}), Map.entry("NYSE", new String[] {"SMART", "USD"}),
            Map.entry("NASDAQ", new String[] {"SMART", "USD"}), Map.entry("BATS", new String[] {"SMART", "USD"}), Map.entry("PAR", new String[] {"SBF", "EUR"}),
            Map.entry("AMS", new String[] {"AEB", "EUR"}), Map.entry("BRU", new String[] {"ENEXT.BE", "EUR"}), Map.entry("LIS", new String[] {"BVL", "EUR"}),
            Map.entry("MSE", new String[] {"BM", "EUR"}), Map.entry("FRA", new String[] {"IBIS", "EUR"}), Map.entry("OSL", new String[] {"OSE", "NOK"}),
            Map.entry("ASX", new String[] {"ASX", "AUD"}), Map.entry("SGX", new String[] {"SGX", "SGD"}));
    static final Map<String, Object[]> OPEN = Map.of("UK", new Object[] {"Europe/London", 8, 0}, "EU", new Object[] {"Europe/Paris", 9, 0},
            "US", new Object[] {"America/New_York", 9, 30}, "APAC", new Object[] {"Australia/Sydney", 10, 0}, "INDEX", new Object[] {"Europe/Berlin", 9, 0});
    static final Map<String, Object[]> AUCTION_END = Map.of("ASX", new Object[] {"Australia/Sydney", 10, 12}, "SGX", new Object[] {"Asia/Singapore", 9, 2});
    static final int AUCTION_MINUTES = 2;
    static final Map<String, Integer> BOARD_LOT = Map.of("SGX", 100);
    /** The clock (the checks set their own day and time). */
    static Clock clock = Clock.systemUTC();

    // --- submit.py's helpers ------------------------------------------------------------------------------------
    static String ibSymbol(String ticker, String market) {
        return market.equals("US") ? ticker.replace('.', ' ') : ticker;
    }

    static Broker.Share shareOf(String ticker, String market) {
        int k = ticker.indexOf(':');
        if (k >= 0) {
            String[] v = EXCHANGE.get(ticker.substring(0, k));
            if (v == null) return null;
            return new Broker.Share(0, ticker.substring(k + 1), v[0], "", v[1]);
        }
        String[] v = VENUE.get(market);
        return new Broker.Share(0, ibSymbol(ticker, market), v[0], "", v[1]);
    }

    static double roundTo(double x, double tick, String how) {
        double n = x / tick;
        n = how.equals("down") ? Math.floor(n + 1e-9) : how.equals("up") ? Math.ceil(n - 1e-9) : Math.rint(n);
        return Math.round(n * tick * 1e10) / 1e10;
    }

    static double num(Object v) {
        return v instanceof Number ? ((Number) v).doubleValue() : v instanceof String && !((String) v).isEmpty() ? Double.parseDouble((String) v) : Double.NaN;
    }

    static boolean has(Map<String, Object> m, String k) {
        return m.get(k) != null;
    }

    static String g(double x) {  // Python's {:g}
        if (Double.isNaN(x)) return "nan";
        String s = String.format(Locale.ROOT, "%.6g", x);
        if (s.contains("e")) {
            String[] p = s.split("e");
            String m = p[0].contains(".") ? p[0].replaceAll("0+$", "").replaceAll("\\.$", "") : p[0];
            int e = Integer.parseInt(p[1]);
            return m + "e" + (e < 0 ? "-" : "+") + String.format(Locale.ROOT, "%02d", Math.abs(e));
        }
        return s.contains(".") ? s.replaceAll("0+$", "").replaceAll("\\.$", "") : s;
    }

    static double sharesFor(Map<String, Object> o, double money, double price) {
        if (!(price > 0)) return 0;
        String t = String.valueOf(o.getOrDefault("ticker", ""));
        String ex = t.contains(":") ? t.substring(0, t.indexOf(':')) : "";
        int lot = BOARD_LOT.getOrDefault(ex, 1);
        return Math.floor(money / price / lot + 1e-9) * lot;
    }

    static double capitalOf(Map<String, Object> o, double capital) {
        double c = has(o, "capital") && num(o.get("capital")) != 0 ? num(o.get("capital")) : capital;
        return has(o, "maxCapital") && num(o.get("maxCapital")) != 0 ? Math.min(c, num(o.get("maxCapital"))) : c;
    }

    static double perShare(Map<String, Object> o, String market) {
        return market.equals("UK") ? num(o.get("limit")) / 100.0 : num(o.get("limit"));
    }

    static String auctionEndUtc(String market, String ticker) {
        DateTimeFormatter f = DateTimeFormatter.ofPattern("yyyyMMdd-HH:mm:ss");
        String ex = ticker.contains(":") ? ticker.substring(0, ticker.indexOf(':')) : "";
        Object[] a = AUCTION_END.get(ex);
        if (a != null) {
            ZonedDateTime t = ZonedDateTime.now(clock.withZone(ZoneId.of((String) a[0]))).withHour((int) a[1]).withMinute((int) a[2]).withSecond(0).withNano(0);
            return t.withZoneSameInstant(ZoneOffset.UTC).format(f);
        }
        Object[] o = OPEN.get(market);
        ZonedDateTime opens = ZonedDateTime.now(clock.withZone(ZoneId.of((String) o[0]))).withHour((int) o[1]).withMinute((int) o[2]).withSecond(0).withNano(0);
        return opens.plusMinutes(AUCTION_MINUTES).withZoneSameInstant(ZoneOffset.UTC).format(f);
    }

    static String said(List<String> msgs) {
        return msgs.isEmpty() ? "" : " [IBKR: " + String.join(" | ", msgs) + "]";
    }

    /** sell_out: at the close (MOC) or at the next price; a limit at the 20-day low when that does not survive. */
    static String[] sellOut(Broker ib, Broker.Share share, double qty, String ref, boolean atClose) {
        Broker.Share c = ib.exitShare(share);
        if (c == null) return new String[] {"false", share.symbol() + ": not found at IBKR, NOT SOLD"};
        String kind = atClose ? "at the close" : "at market";
        Broker.Fate f = ib.fate(ib.place(c, Broker.NewOrder.of("SELL", atClose ? "MOC" : "MKT", qty, 0, 0, ref, "DAY")), 20);
        String s1 = said(f.messages());
        if (!f.fate().equals("dead")) return new String[] {"true", c.symbol() + ": sell " + g(qty) + " " + kind + ": " + f.fate() + s1};
        double lim = ib.floorPrice(c);
        if (Double.isNaN(lim)) return new String[] {"false", c.symbol() + ": sell " + kind + " did not survive" + s1 + "; no price for a limit: NOT SOLD"};
        Broker.Fate f2 = ib.fate(ib.place(c, Broker.NewOrder.of("SELL", "LMT", qty, lim, 0, ref, "DAY")), 20);
        String s2 = said(f2.messages());
        if (f2.fate().equals("dead")) return new String[] {"false", c.symbol() + ": sell " + kind + " did not survive" + s1 + "; limit at the 20-day low did not survive either" + s2 + ": NOT SOLD"};
        return new String[] {"true", c.symbol() + ": sell " + kind + " did not survive" + s1 + "; limit at the 20-day low instead: " + f2.fate() + s2};
    }

    /**
     * The named shares' whole positions sold at the next price, in any market: each share's working orders cancelled,
     * then a day market sell on its primary exchange (an exchange that is shut holds it for its next open). For
     * positions no book manages (1 Dec: APAC and US shares from before the same-day books, held with borrowed AUD and
     * SGD; their sale brings the currency back).
     */
    static List<String> flatten(Broker ib, List<String> symbols, String today) {
        List<String> out = new ArrayList<>();
        Map<String, Broker.Position> held = new LinkedHashMap<>();
        for (Broker.Position p : ib.positions()) if (p.qty() > 0) held.put(p.share().symbol(), p);
        for (String sym : symbols) {
            Broker.Position p = held.get(sym);
            if (p == null) {
                out.add(sym + ": not held");
                continue;
            }
            for (Broker.Ord o : ib.openOrders()) if (o.share().symbol().equals(sym) && !o.dead()) ib.cancel(o.orderId());
            Broker.Share c = ib.exitShare(p.share());
            int id = ib.place(c != null ? c : p.share(), Broker.NewOrder.of("SELL", "MKT", p.qty(), 0, 0, "ofm-FLAT-" + today, "DAY"));
            Broker.Fate f = ib.fate(id, 15);
            out.add(sym + ": sell " + g(p.qty()) + " at the next price: " + f.fate() + said(f.messages()));
        }
        return out;
    }

    // --- the book -------------------------------------------------------------------------------------------------
    private final Broker ib;
    private final String market;
    private final String action;
    private final Path statePath;
    private final double capital;
    private final Map<String, Object> st;
    private final String stopRef;
    private final String ref;
    private final String today;
    private final List<String> lines = new ArrayList<>();
    private Map<String, Broker.Position> held;

    Holds(Broker ib, String market, String action, Path statePath, double capital, LocalDate today) throws IOException {
        this.ib = ib;
        this.market = market;
        this.action = action;
        this.statePath = statePath;
        this.capital = capital;
        this.today = today.toString();
        this.stopRef = "ofm-" + market + "S";
        this.ref = "ofm-" + market + "H-" + this.today;
        Map<String, Object> s = statePath != null && Files.exists(statePath)
                ? JsonParse.object(Files.readString(statePath, StandardCharsets.UTF_8)) : new LinkedHashMap<>();
        s.putIfAbsent("positions", new LinkedHashMap<>());
        s.putIfAbsent("pending", new LinkedHashMap<>());
        s.putIfAbsent("stopped", new LinkedHashMap<>());
        s.putIfAbsent("plans", new LinkedHashMap<>());
        this.st = s;
    }

    @SuppressWarnings("unchecked")
    private Map<String, Object> map(String k) {
        return (Map<String, Object>) st.get(k);
    }

    @SuppressWarnings("unchecked")
    private static Map<String, Object> asMap(Object v) {
        return v instanceof Map ? (Map<String, Object>) v : new LinkedHashMap<>();
    }

    private List<Broker.Ord> stopsOf(String sym) {
        List<Broker.Ord> r = new ArrayList<>();
        for (Broker.Ord t : ib.openOrders()) if (t.share().symbol().equals(sym) && t.ref() != null && t.ref().startsWith(stopRef) && !t.dead()) r.add(t);
        return r;
    }

    private void cancelStops(String sym) {
        for (Broker.Ord t : stopsOf(sym)) ib.cancel(t.orderId());
    }

    private List<Broker.Ord> rebuysOf(String sym) {
        List<Broker.Ord> r = new ArrayList<>();
        for (Broker.Ord t : stopsOf(sym)) if (t.action().equals("BUY")) r.add(t);
        return r;
    }

    private static boolean sameBack(Broker.Ord o, double back, double rebuy, boolean trail) {
        if (trail) return o.type().equals("TRAIL LIMIT") && Math.abs(o.trailPercent() - Math.round(100 * rebuy * 100) / 100.0) < 1e-9;
        return !o.type().equals("TRAIL LIMIT") && Math.abs(o.aux() - back) < 1e-9;
    }

    /** set_stop: the position's stop at `level` with (rebuy) its buy-back coupled to it; kept when both are there. */
    String setStop(String sym, Broker.Share share, double qty, double level, Object rebuyObj, Object trailObj) {
        Broker.Share c = share == null ? null : ib.exitShare(share);
        if (c == null) return sym + ": not found at IBKR, NO STOP";
        Broker.Ticks t = ib.ticks(c);
        boolean trail = Boolean.TRUE.equals(trailObj);
        double rebuy = rebuyObj == null ? 0 : num(rebuyObj);
        double lim = roundTo(level, t.at(level), "down");
        Double back = rebuy != 0 ? roundTo(lim * (1 + rebuy), t.at(lim * (1 + rebuy)), "up") : null;
        List<Broker.Ord> cur = stopsOf(sym);
        List<Broker.Ord> sells = new ArrayList<>(), buys = new ArrayList<>();
        for (Broker.Ord o : cur) (o.action().equals("SELL") ? sells : buys).add(o);
        if (sells.size() == 1 && Math.abs(sells.get(0).aux() - lim) < 1e-9 && sells.get(0).qty() == qty
                && (back == null && buys.isEmpty() || back != null && buys.size() == 1 && sameBack(buys.get(0), back, rebuy, trail))) {
            return sym + ": its stop kept" + (back != null ? ", with its buy-back" : "");
        }
        cancelStops(sym);
        Broker.NewOrder stop = Broker.NewOrder.of("SELL", "STP", qty, 0, lim, stopRef + "-" + today, "GTC");
        if (back != null) stop = stop.held();
        int stopId = ib.place(c, stop);
        if (back == null) {
            Broker.Fate f = ib.fate(stopId, 20);
            return sym + ": stop placed (good till cancelled): " + f.fate() + said(f.messages());
        }
        double cap = roundTo(back * 1.01, t.at(back * 1.01), "down");
        Broker.NewOrder child;
        if (trail) {
            double off = roundTo(back * 0.01, t.at(back), "down");
            if (off == 0) off = t.at(back);
            child = new Broker.NewOrder("BUY", "TRAIL LIMIT", qty, 0, 0, stopRef + "B-" + today, "GTC", null, stopId, true,
                    Math.round(100 * rebuy * 100) / 100.0, back, off);
        } else {
            child = new Broker.NewOrder("BUY", "STP LMT", qty, cap, back, stopRef + "B-" + today, "GTC", null, stopId, true, 0, 0, 0);
        }
        Broker.Fate f = ib.fate(ib.place(c, child), 20);
        Broker.Fate f0 = ib.fate(stopId, 20);
        List<String> msgs = new ArrayList<>(f0.messages());
        msgs.addAll(f.messages());
        String how = trail ? String.format(Locale.ROOT, "trailing %.2f%% over the lowest price after the stop", 100 * rebuy)
                : "at its level (with a cap)";
        return sym + ": stop placed with its buy-back " + how + " coupled to it, good till cancelled: " + f0.fate() + "/" + f.fate() + said(msgs);
    }

    private Broker.Share planShare(Map<String, Object> plan) {
        Object id = plan.get("conId");
        return id == null ? null : new Broker.Share((int) num(id), "", "SMART", "", "");
    }

    /** bought_back: a share bought again by its buy-back order: a position again, its stop from the price paid. */
    private String boughtBack(String sym, double qty, double entry, String why) {
        Map<String, Object> plan = asMap(map("stopped").remove(sym));
        Map<String, Object> pos = new LinkedHashMap<>(plan);
        pos.remove("stoppedOn");
        pos.put("qty", qty);
        pos.put("entry", entry);
        pos.put("since", today);
        pos.put("closes", 0L);
        pos.remove("offered");
        pos.remove("exiting");
        Object rel = plan.get("rebuyStopRel");
        pos.put("stop", rel != null ? entry * (1 + num(rel)) : 0.95 * entry);
        map("positions").put(sym, pos);
        return sym + ": bought back " + g(qty) + " (" + why + "); "
                + setStop(sym, planShare(plan), qty, num(pos.get("stop")), plan.get("rebuyStop"), plan.get("rebuyTrail"));
    }

    /** A position from its plan (kept at the placing): the price paid, its days, exit level, stop and buy-back. */
    private Map<String, Object> position(long conId, double q, double entry, Map<String, Object> plan) {
        Map<String, Object> pos = new LinkedHashMap<>();
        pos.put("conId", conId);
        pos.put("qty", q);
        pos.put("entry", entry);
        pos.put("since", today);
        pos.put("closes", 0L);
        pos.put("exitAbove", plan.containsKey("exitAbove") && plan.get("exitAbove") == null ? null : (plan.get("exitAbove") == null ? 0.0 : num(plan.get("exitAbove"))));
        long days = st.get("bookDays") instanceof Number ? ((Number) st.get("bookDays")).longValue() : 5L;
        pos.put("days", plan.get("days") == null || num(plan.get("days")) == 0 ? days : (long) num(plan.get("days")));
        if (plan.get("stopPrice") != null) {
            double lvl = num(plan.get("stopPrice"));
            pos.put("stop", lvl < entry ? lvl : 0.95 * entry);
            pos.put("scale", plan.get("scale") == null || num(plan.get("scale")) == 0 ? 1.0 : num(plan.get("scale")));
        }
        if (plan.get("rebuyStop") != null) {
            pos.put("rebuyStop", plan.get("rebuyStop"));
            pos.put("rebuyStopRel", plan.get("rebuyStopRel"));
            pos.put("rebuyTrail", Boolean.TRUE.equals(plan.get("rebuyTrail")));
        }
        return pos;
    }

    /**
     * IBKR is the truth: a share this book bought (its plan kept since the placing, or a fill or filled order with
     * the book's reference, any day) that IBKR holds but the book has not recorded becomes a position, at IBKR's
     * average cost. 24 Nov, APAC: the close looked for the fills of the NAS's date, not Sydney's, and recorded none.
     * Only the same contract as the plan's, and at most the quantity the book bought.
     */
    private void adopt(boolean withToday) {
        Map<String, Object> plans = map("plans");
        String oldest = LocalDate.parse(today).minusDays(14).toString();
        plans.values().removeIf(x -> String.valueOf(asMap(x).getOrDefault("placed", "")).compareTo(oldest) < 0);
        String mine = "ofm-" + market + "H-";
        Map<String, Double> bought = new LinkedHashMap<>(), paid = new HashMap<>();
        Map<String, Integer> conIds = new HashMap<>();
        Set<String> todays = new LinkedHashSet<>();  // filled under today's reference: the close records them from their fills
        for (Broker.Fill f : ib.fills()) {
            if (f.ref() == null || !f.ref().startsWith(mine) || !f.side().equals("BOT")) continue;
            if (f.ref().equals(ref)) todays.add(f.share().symbol());
            bought.merge(f.share().symbol(), f.shares(), Double::sum);
            paid.merge(f.share().symbol(), f.shares() * f.price(), Double::sum);
            conIds.put(f.share().symbol(), f.share().conId());
        }
        for (Broker.Ord o : ib.completedOrders()) {
            if (o.ref() == null || !o.ref().startsWith(mine) || !o.action().equals("BUY") || o.filled() <= 0) continue;
            String sym = o.share().symbol();
            bought.merge(sym, o.filled(), Math::max);
            conIds.putIfAbsent(sym, o.share().conId());
        }
        Set<String> cands = new LinkedHashSet<>(map("pending").keySet());
        cands.addAll(plans.keySet());
        cands.addAll(bought.keySet());
        for (String sym : cands) {
            if (map("positions").containsKey(sym) || map("stopped").containsKey(sym) || (!withToday && todays.contains(sym))) continue;
            Broker.Position p = held.get(sym);
            if (p == null || p.qty() <= 0) continue;
            Map<String, Object> plan = asMap(map("pending").get(sym));
            if (plan.isEmpty()) plan = asMap(plans.get(sym));
            long want = plan.get("conId") != null ? (long) num(plan.get("conId")) : conIds.getOrDefault(sym, 0);
            if (want != 0 && p.share().conId() != 0 && want != p.share().conId()) continue;  // another share of the same symbol
            if (plan.isEmpty() && !bought.containsKey(sym)) continue;
            double cap = plan.get("qty") != null ? num(plan.get("qty")) : bought.getOrDefault(sym, 0.0);
            double q = cap > 0 ? Math.min(p.qty(), cap) : p.qty();
            double entry = p.avgCost() > 0 ? p.avgCost() : paid.getOrDefault(sym, 0.0) / Math.max(1e-9, bought.getOrDefault(sym, 0.0));
            if (!(entry > 0)) {
                lines.add(sym + ": IBKR holds it, bought by the book, but no price paid known: NOT RECORDED");
                continue;
            }
            Map<String, Object> pos = position(p.share().conId(), q, entry, plan);
            pos.put("adopted", today);
            map("positions").put(sym, pos);
            plans.remove(sym);
            lines.add(sym + ": recorded: IBKR holds " + g(q) + " the book bought but had not recorded" + (plan.isEmpty() ? " (its plan lost: no stop until the strategy updates it)" : ""));
        }
    }

    /**
     * The close's catch-up, when its window was missed (24 Nov: IB Gateway hung through the UK's and EU's closes): the
     * day's buys recorded from IBKR (with today's, see adopt) and every held position's stop placed: good till
     * cancelled, so valid after the close. Nothing is offered at the close (that is past), and the day does not count
     * among a position's closes.
     */
    private void record() {
        for (Map.Entry<String, Object> e : map("positions").entrySet()) {
            String sym = e.getKey();
            Broker.Position p = held.get(sym);
            Map<String, Object> pos = asMap(e.getValue());
            if (p == null || pos.get("stop") == null || num(pos.get("stop")) == 0) continue;
            double qty = Math.min(pos.get("qty") != null ? num(pos.get("qty")) : p.qty(), p.qty());
            lines.add(setStop(sym, p.share(), qty, num(pos.get("stop")), pos.get("rebuyStop"), pos.get("rebuyTrail")));
        }
        st.put("pending", new LinkedHashMap<>());  // the day's buys not filled ended with the session (day orders)
    }

    /**
     * The same-day buy-back (the plan's bracketRebuy): once the day's bracket stop has sold (all of its order), a buy
     * order at that level for the shares it sold (a limit when it is under the stop's level, else a buy-stop), a day order, with the trade's take-profit (bracketTake) as its
     * child; what it buys is sold with the rest in the closing auction (close), and a buy-back not triggered by then is
     * cancelled first. Placed once a day per share (rebuyDay), by the session's protect runs (every few minutes).
     */
    private void rebuyDay() {
        Map<String, Object> done = asMap(st.get("rebuyDay"));
        st.put("rebuyDay", done);
        String lref = stopRef + "L-" + today;
        Map<String, double[]> sold = new LinkedHashMap<>();
        Map<String, Broker.Share> soldShare = new HashMap<>();
        for (Broker.Fill f : ib.fills()) {
            if (lref.equals(f.ref()) && f.side().equals("SLD")) {
                sold.computeIfAbsent(f.share().symbol(), k -> new double[1])[0] += f.shares();
                soldShare.putIfAbsent(f.share().symbol(), f.share());
            }
        }
        for (Map.Entry<String, double[]> e : sold.entrySet()) {
            String sym = e.getKey();
            if (today.equals(done.get(sym))) continue;
            Map<String, Object> plan = asMap(map("plans").get(sym));
            if (!today.equals(plan.get("placed")) || !has(plan, "bracketRebuy") || num(plan.get("bracketRebuy")) <= 0) continue;
            boolean partly = false;
            for (Broker.Ord t : stopsOf(sym)) if (lref.equals(t.ref()) && t.remaining() > 0) partly = true;
            if (partly) {
                lines.add(sym + ": its stop partly sold (" + g(e.getValue()[0]) + " so far): bought back once it has all sold");
                continue;
            }
            Broker.Share c = ib.exitShare(soldShare.get(sym));
            if (c == null) {
                lines.add(sym + ": not found at IBKR, NO BUY-BACK");
                done.put(sym, today);
                continue;
            }
            Broker.Ticks tt = ib.ticks(c);
            double q = e.getValue()[0], at = num(plan.get("bracketRebuy"));
            boolean take = has(plan, "bracketTake") && num(plan.get("bracketTake")) > 0;
            // under the stop's level: a buy limit (bought on a further fall); at or over it: a buy-stop (bought on the recovery)
            boolean under = has(plan, "bracketStopAt") && at < num(plan.get("bracketStopAt")) - 1e-9;
            double px = roundTo(at, tt.at(at), under ? "down" : "up");
            int id = ib.place(c, (under ? Broker.NewOrder.of("BUY", "LMT", q, px, 0, stopRef + "R-" + today, "DAY")
                    : Broker.NewOrder.of("BUY", "STP", q, 0, px, stopRef + "R-" + today, "DAY")).child(0, !take));
            String how = "its stop sold: a buy-back of " + g(q) + (under ? " by a limit at " : " by a buy-stop at ") + g(px);
            if (take) {
                double tk = num(plan.get("bracketTake"));
                ib.place(c, Broker.NewOrder.of("SELL", "LMT", q, roundTo(tk, tt.at(tk), "up"), 0, stopRef + "T-" + today, "DAY").child(id, true));
                how += " with its take-profit at " + g(roundTo(tk, tt.at(tk), "up"));
            }
            Broker.Fate f = ib.fate(id, 20);
            done.put(sym, today);
            lines.add(sym + ": " + how + " (the rest in the closing auction): " + f.fate() + said(f.messages()));
        }
    }

    /**
     * The leftovers of the book (liquidate): every position it holds at IBKR from an earlier day (a multi-day strategy's,
     * before the market turned to same-day trading) sold now, at the next price, its stops (and any buy-back) cancelled
     * first; today's trades are left to their own bracket and the close.
     */
    private void liquidate() {
        for (Map.Entry<String, Object> e : map("positions").entrySet()) {
            String sym = e.getKey();
            Map<String, Object> pos = asMap(e.getValue());
            if (!held.containsKey(sym) || today.equals(pos.get("since"))) continue;
            if (today.equals(pos.get("exiting"))) {
                lines.add(sym + ": already being sold today");
                continue;
            }
            Broker.Position h = held.get(sym);
            double qty = Math.min(pos.get("qty") != null ? num(pos.get("qty")) : h.qty(), h.qty());
            cancelStops(sym);
            String[] r = sellOut(ib, h.share(), qty, ref + "-exit", false);
            if (r[0].equals("true")) pos.put("exiting", today);
            lines.add(sym + ": held since " + pos.get("since") + " (an earlier strategy's), sold now: " + r[1]);
        }
        for (String sym : new ArrayList<>(map("stopped").keySet())) {  // an earlier strategy's buy-backs: cancelled
            for (Broker.Ord t : rebuysOf(sym)) ib.cancel(t.orderId());
            map("stopped").remove(sym);
            lines.add(sym + ": an earlier strategy's buy-back order cancelled");
        }
    }

    @SuppressWarnings("unchecked")
    private void protect() {
        rebuyDay();
        List<Object> execs = st.get("rebuyExecs") instanceof List ? (List<Object>) st.get("rebuyExecs") : new ArrayList<>();
        st.put("rebuyExecs", execs);
        Set<Object> seen = new LinkedHashSet<>(execs);
        Map<String, double[]> got = new LinkedHashMap<>();
        Map<String, List<String>> ids = new HashMap<>();
        for (Broker.Fill f : ib.fills()) {
            if (f.ref() != null && f.ref().startsWith(stopRef + "B") && f.side().equals("BOT") && !seen.contains(f.execId())) {
                double[] v = got.computeIfAbsent(f.share().symbol(), k -> new double[2]);
                v[0] += f.shares();
                v[1] += f.shares() * f.price();
                ids.computeIfAbsent(f.share().symbol(), k -> new ArrayList<>()).add(f.execId());
            }
        }
        for (Map.Entry<String, double[]> e : got.entrySet()) {
            String sym = e.getKey();
            double q = e.getValue()[0], v = e.getValue()[1];
            boolean partly = false;
            for (Broker.Ord t : rebuysOf(sym)) if (t.filled() > 0 && t.remaining() > 0) partly = true;
            if (partly) {
                lines.add(sym + ": its buy-back partly filled (" + g(q) + " so far): taken when complete");
                continue;
            }
            if (map("positions").containsKey(sym) && !map("stopped").containsKey(sym)) {
                Map<String, Object> was = new LinkedHashMap<>(asMap(map("positions").remove(sym)));
                was.put("stoppedOn", today);
                map("stopped").put(sym, was);
            }
            if (map("stopped").containsKey(sym)) lines.add(boughtBack(sym, q, v / q, "its buy-back order filled"));
            List<Object> all = new ArrayList<>(execs);
            all.addAll(ids.get(sym));
            st.put("rebuyExecs", new ArrayList<>(all.subList(Math.max(0, all.size() - 500), all.size())));
            execs = (List<Object>) st.get("rebuyExecs");
        }
        intraday();
    }

    /**
     * The 5-minute checks (protect runs every 5 minutes through the session): each of today's bought positions under
     * the rule the scan learnt (the orders file's "intraday", kept at the placing), on the share's last finished
     * 5-minute bar, the same rule the backtest replays (include/scan/intraday.hpp): sold at once when `cut` sigma
     * under the buy (its bracket cancelled first); the take-profit lowered to `takeCap` sigma over the buy; the stop
     * raised to the buy from `be` sigma over it, or trailed `trail` sigma under the bar's close from `trailAt` sigma.
     * The bracket's legs are changed in place (their ids kept: still one-cancels-other); a stop only rises, a
     * take-profit only falls.
     */
    private void intraday() {
        Map<String, Object> rule = asMap(st.get("intraday"));
        if (!today.equals(rule.get("day"))) return;
        double cut = num(rule.getOrDefault("cut", 0.0)), cap = num(rule.getOrDefault("takeCap", 0.0)), be = num(rule.getOrDefault("be", 0.0)),
                trailAt = num(rule.getOrDefault("trailAt", 0.0)), trail = num(rule.getOrDefault("trail", 1.0));
        if (cut <= 0 && cap <= 0 && be <= 0 && trailAt <= 0) return;
        Map<String, double[]> got = new LinkedHashMap<>();  // symbol -> bought, cost, sold
        Map<String, Broker.Share> shares = new LinkedHashMap<>();
        for (Broker.Fill f : ib.fills()) {
            if (f.ref() == null) continue;
            String sym = f.share().symbol();
            double[] v = got.computeIfAbsent(sym, k -> new double[3]);
            if (f.ref().equals(ref) && f.side().equals("BOT")) {
                v[0] += f.shares();
                v[1] += f.shares() * f.price();
                shares.put(sym, f.share());
            } else if (f.ref().startsWith("ofm-" + market) && f.side().equals("SLD")) v[2] += f.shares();
        }
        for (Map.Entry<String, double[]> e : got.entrySet()) {
            String sym = e.getKey();
            double[] v = e.getValue();
            double qty = v[0] - v[2];
            Map<String, Object> plan = asMap(map("plans").get(sym));
            double sigma = num(plan.getOrDefault("sigma", 0.0));
            if (v[0] <= 0 || qty <= 1e-9 || !(sigma > 0)) continue;
            double entry = v[1] / v[0];
            List<double[]> bars = ib.todayBars5(shares.get(sym));
            if (bars.isEmpty()) continue;
            double c = bars.get(bars.size() - 1)[3], z = (c / entry - 1) / sigma;
            Broker.Ord take = null, stop = null;
            for (Broker.Ord o : stopsOf(sym)) {
                if (!o.action().equals("SELL")) continue;
                if (o.ref().equals(stopRef + "T-" + today)) take = o;
                if (o.ref().equals(stopRef + "L-" + today)) stop = o;
            }
            Broker.Share cx = ib.exitShare(shares.get(sym));
            Broker.Ticks tk = ib.ticks(cx != null ? cx : shares.get(sym));
            if (cut > 0 && z <= -cut) {
                cancelStops(sym);
                ib.place(cx != null ? cx : shares.get(sym), Broker.NewOrder.of("SELL", "MKT", qty, 0, 0, stopRef + "X-" + today, "DAY"));
                lines.add(sym + ": " + g(z) + " sigma under the buy at the 5-minute check: sold (" + (long) qty + ", its bracket cancelled)");
                continue;
            }
            if (cap > 0 && take != null) {
                double lv = roundTo(entry * (1 + cap * sigma), tk.at(entry * (1 + cap * sigma)), "up");
                if (lv < take.limit() - 1e-9 && ib.modify(take, lv, 0)) lines.add(sym + ": take-profit lowered " + g(take.limit()) + " -> " + g(lv) + " (+" + g(cap) + " sigma)");
            }
            double want = 0;
            if (trailAt > 0 && z >= trailAt) want = c * (1 - trail * sigma);
            else if (be > 0 && z >= be) want = entry;
            if (want > 0 && stop != null) {
                double lv = roundTo(want, tk.at(want), "down");
                if (lv > stop.aux() + 1e-9 && ib.modify(stop, 0, lv)) lines.add(sym + ": stop raised " + g(stop.aux()) + " -> " + g(lv) + " (" + g(z) + " sigma over the buy)");
            }
        }
    }

    /** Runs the step; returns submit.py's last line (the step's summary). */
    @SuppressWarnings("unchecked")
    String run(Map<String, Object> book) throws IOException {
        held = new LinkedHashMap<>();
        for (Broker.Position p : ib.positions()) if (p.qty() > 0) held.put(p.share().symbol(), p);
        adopt(action.equals("record"));
        if (action.equals("protect")) protect();
        if (action.equals("record")) record();
        if (action.equals("liquidate")) liquidate();
        // a same-day book (its orders held one day): what the book still holds from an earlier day is sold at the open
        if (action.equals("place") && book != null && book.get("days") != null && num(book.get("days")) == 1) liquidate();
        if (action.equals("place")) place(book == null ? new LinkedHashMap<>() : book);
        else if (action.equals("close")) close();
        ib.sleep(2);
        save();
        return market + " multi-day book (" + action + "): " + map("positions").size() + " held" + (lines.isEmpty() ? "" : ": " + String.join("; ", lines));
    }

    List<String> lines() {
        return lines;
    }

    void save() throws IOException {
        if (statePath == null) return;
        Path tmp = Path.of(statePath + ".tmp");
        Files.writeString(tmp, Json.write(st), StandardCharsets.UTF_8);
        Files.move(tmp, statePath, StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.ATOMIC_MOVE);
    }

    @SuppressWarnings("unchecked")
    private void place(Map<String, Object> book) {
        // the 5-minute rule the scan learnt for this book (ofm_scan, include/scan/intraday.hpp): protect applies it today
        if (book.get("intraday") instanceof Map) {
            Map<String, Object> rule = new LinkedHashMap<>(asMap(book.get("intraday")));
            rule.put("day", today);
            st.put("intraday", rule);
        }
        protect();
        for (String sym : new ArrayList<>(map("stopped").keySet())) {
            if (held.containsKey(sym) && !map("positions").containsKey(sym)) {
                Broker.Position h = held.get(sym);
                double entry = h.avgCost() != 0 ? h.avgCost() : num(asMap(map("stopped").get(sym)).getOrDefault("entry", 0.0));
                lines.add(boughtBack(sym, h.qty(), entry, "held again"));
            }
        }
        for (String sym : new ArrayList<>(map("positions").keySet())) {
            if (held.containsKey(sym)) continue;
            Map<String, Object> pos = asMap(map("positions").remove(sym));
            boolean working = false;
            for (Broker.Ord t : rebuysOf(sym)) if (!t.dead()) working = true;
            if (pos.get("rebuyStop") != null && num(pos.get("rebuyStop")) != 0 && working) {
                Map<String, Object> was = new LinkedHashMap<>(pos);
                was.put("stoppedOn", today);
                map("stopped").put(sym, was);
                lines.add(sym + ": sold by its stop; its buy-back order works");
            } else {
                lines.add(sym + ": sold (no longer held)");
            }
        }
        Map<String, Object> before = asMap(st.get("pending"));
        st.put("pending", new LinkedHashMap<>());
        Set<String> working = new LinkedHashSet<>();
        for (Broker.Ord t : ib.openOrders()) if (ref.equals(t.ref()) && t.action().equals("BUY") && !t.dead()) working.add(t.share().symbol());
        Map<String, Map<String, Object>> upd = new LinkedHashMap<>();
        Object ups = book.get("updates");
        if (ups instanceof List) {
            for (Object x : (List<Object>) ups) {
                Map<String, Object> u = asMap(x);
                Object t = u.get("ticker");
                if (t == null || String.valueOf(t).isEmpty()) continue;
                String tk = String.valueOf(t);
                upd.put(ibSymbol(tk.substring(tk.lastIndexOf(':') + 1), market), u);
            }
        }
        for (String sym : new ArrayList<>(map("stopped").keySet())) {  // a stopped share's buy-back works while the strategy still wants it
            Map<String, Object> u = upd.get(sym);
            if (u == null || Boolean.FALSE.equals(u.getOrDefault("keep", true))) {
                for (Broker.Ord t : rebuysOf(sym)) ib.cancel(t.orderId());
                map("stopped").remove(sym);
                lines.add(sym + ": the strategy no longer wants it: its buy-back order cancelled");
            } else if (u.get("rebuyStopRel") != null) {
                asMap(map("stopped").get(sym)).put("rebuyStopRel", num(u.get("rebuyStopRel")));
            }
        }
        for (Map.Entry<String, Object> e : map("positions").entrySet()) {
            String sym = e.getKey();
            Map<String, Object> pos = asMap(e.getValue());
            Map<String, Object> u = upd.get(sym);
            if (u == null || !held.containsKey(sym)) continue;
            Broker.Position h = held.get(sym);
            if (Boolean.FALSE.equals(u.getOrDefault("keep", true))) {
                if (today.equals(pos.get("exiting"))) {
                    lines.add(sym + ": already sold at the open today");
                    continue;
                }
                double qty = Math.min(pos.get("qty") != null ? num(pos.get("qty")) : h.qty(), h.qty());
                cancelStops(sym);
                String[] r = sellOut(ib, h.share(), qty, ref + "-exit", false);
                if (r[0].equals("true")) pos.put("exiting", today);
                lines.add(sym + ": the model no longer holds it (" + String.format(Locale.ROOT, "%+.2f", 100 * (u.get("expected") == null ? 0 : num(u.get("expected"))))
                        + "% expected), sold at the open: " + r[1]);
            } else if (u.get("stopPrice") != null && pos.get("scale") != null && num(pos.get("scale")) != 0) {
                pos.put("stop", num(u.get("stopPrice")) * num(pos.get("scale")));
                if (u.get("rebuyStop") != null) pos.put("rebuyStop", num(u.get("rebuyStop")));
                if (u.get("rebuyStopRel") != null) pos.put("rebuyStopRel", num(u.get("rebuyStopRel")));
                if (u.get("rebuyTrail") != null) pos.put("rebuyTrail", Boolean.TRUE.equals(u.get("rebuyTrail")));
                double qty = Math.min(pos.get("qty") != null ? num(pos.get("qty")) : h.qty(), h.qty());
                lines.add(setStop(sym, h.share(), qty, num(pos.get("stop")), pos.get("rebuyStop"), pos.get("rebuyTrail")));
            } else if (u.get("exitAbove") != null && Math.abs(num(u.get("exitAbove")) - (pos.get("exitAbove") == null ? 0 : num(pos.get("exitAbove")))) > 1e-9) {
                lines.add(sym + ": kept; its exit level " + String.format(Locale.ROOT, "%+.2f%% -> %+.2f%%", 100 * (pos.get("exitAbove") == null ? 0 : num(pos.get("exitAbove"))),
                        100 * num(u.get("exitAbove"))) + " above the price paid");
                pos.put("exitAbove", num(u.get("exitAbove")));
            }
        }
        // The book's slots not held: its own positions only (positions with no plan of their own: an earlier book's).
        int own = 0;
        for (Object p : map("positions").values()) if (asMap(p).containsKey("days")) own++;
        long slots = book.get("slots") instanceof Number ? ((Number) book.get("slots")).longValue() : 10;
        long free = Math.max(0, slots - own);
        if (own < map("positions").size()) {
            lines.add((map("positions").size() - own) + " positions of an earlier book held (sold by their own rule); " + free + " of the book's " + slots + " slots free");
        }
        if (book.get("days") instanceof Number) st.put("bookDays", ((Number) book.get("days")).longValue());
        Object os = book.get("orders");
        for (Object x : os instanceof List ? (List<Object>) os : List.of()) {
            Map<String, Object> o = asMap(x);
            String ticker = String.valueOf(o.get("ticker"));
            String sym = ibSymbol(ticker.substring(ticker.lastIndexOf(':') + 1), market);
            if (free <= 0) {
                lines.add(sym + ": every slot of the book held, not bought");
                continue;
            }
            if (working.contains(sym)) {
                if (before.containsKey(sym)) map("pending").put(sym, before.get(sym));
                free--;
                lines.add(sym + ": its buy of today is already working at IBKR, kept");
                continue;
            }
            if (held.containsKey(sym) || map("positions").containsKey(sym)) {
                lines.add(sym + (held.containsKey(sym) ? ": held at IBKR (bought), not bought again" : ": in the book's positions, not bought again"));
                continue;
            }
            if (map("stopped").containsKey(sym)) {
                lines.add(sym + ": its buy-back order works since its stop, not bought at the open");
                continue;
            }
            Broker.Share c0 = shareOf(ticker, market);
            Broker.Share c = c0 == null ? null : ib.qualify(c0);
            if (c == null) {
                lines.add(sym + ": not found at IBKR");
                continue;
            }
            double px = has(o, "limit") && num(o.get("limit")) != 0 ? num(o.get("limit")) : num(o.get("close"));
            double qty = 0;
            if (px > 0) {
                Map<String, Object> withPx = new LinkedHashMap<>(o);
                withPx.put("limit", px);
                qty = sharesFor(o, capitalOf(o, capital), perShare(withPx, market));
            }
            if (qty < 1) {
                lines.add(sym + ": the amount buys no share");
                continue;
            }
            Broker.NewOrder order;
            String how;
            double scale = 1.0;
            boolean openEntry = "open".equals(o.get("entry")) && has(o, "limit") && has(o, "close");
            if (openEntry || (!Boolean.TRUE.equals(o.get("open")) && has(o, "limit") && num(o.get("limit")) != 0)) {
                double ibkrClose = ib.referenceClose(c);
                // boxed on both sides: a double on one side unboxes the null (24 Nov: a NullPointerException, UK without IBKR data)
                Double r = !Double.isNaN(ibkrClose) ? Double.valueOf(ibkrClose / num(o.get("close"))) : market.equals("UK") ? null : Double.valueOf(1.0);
                Double sc = null;
                if (r != null && r > 0) for (double s : new double[] {1.0, 0.01, 100.0}) if (Math.abs(Math.log(r / s)) < 0.05) { sc = s; break; }
                Broker.Share c2 = ib.exitShare(c);
                if (sc == null || c2 == null) {
                    lines.add(sym + ": no IBKR price to check the price scale against; skipped");
                    continue;
                }
                scale = sc;
                // the buy goes to c (SMART when that is where IBKR found it): its price on that venue's ticks
                // (25 Nov: VUSA's limit on Xetra's ticks, refused at SMART with 110), else the exit's
                Broker.Ticks tb = c.exchange() != null && !c.exchange().equals(c2.exchange()) ? ib.ticks(c) : null;
                Broker.Ticks t = tb != null ? tb : ib.ticks(c2);
                double lim = roundTo(num(o.get("limit")) * scale, t.at(num(o.get("limit")) * scale), "down");
                if (openEntry && Boolean.TRUE.equals(o.get("entryDay"))) {  // entryDay: the auction, then the whole session, at most its limit
                    order = Broker.NewOrder.of("BUY", "LMT", qty, lim, 0, ref, "DAY");
                    how = "in the opening auction, then all day, at most its limit (a day order)";
                } else if (openEntry) {  // the auction only, at most its limit
                    order = Broker.NewOrder.of("BUY", "LMT", qty, lim, 0, ref, "GTD").until(auctionEndUtc(market, ticker));
                    how = "in the opening auction, at most its limit";
                    if (order.goodTill().compareTo(ZonedDateTime.now(clock.withZone(ZoneOffset.UTC)).format(DateTimeFormatter.ofPattern("yyyyMMdd-HH:mm:ss"))) <= 0) {
                        order = Broker.NewOrder.of("BUY", "LMT", qty, lim, 0, ref, "DAY");  // placed by hand after the auction
                        how = "at most its limit (a day order: the opening auction is over)";
                    }
                } else {
                    order = Broker.NewOrder.of("BUY", "LMT", qty, lim, 0, ref, "DAY");
                    how = "at its limit";
                }
            } else {
                order = Broker.NewOrder.of("BUY", "MKT", qty, 0, 0, ref, "DAY");
                how = "in the opening auction";
            }
            // The intraday bracket (bracketTake, bracketStop: the engine's levels, fixed from the decision's close): the buy
            // as the parent (not transmitted yet), then a take-profit limit and a stop, day orders, children of it; the last
            // transmits all three. IBKR works the children only once the buy fills, and one filling cancels the other
            // (a bracket's children are one-cancels-other). Their reference starts with the stops' (cancelStops), so the
            // close cancels what is left before the market-on-close sale.
            boolean bracket = has(o, "bracketTake") || has(o, "bracketStop");
            Double rebuyAt = null, takeAt = null, stopAt = null;  // the same-day buy-back's level and its take-profit (protect places them once the stop sold)
            int id;
            if (bracket) {
                Broker.Share cx = ib.exitShare(c);
                Broker.Ticks tt = ib.ticks(cx != null ? cx : c);
                id = ib.place(c, order.child(0, false));
                boolean hasStop = has(o, "bracketStop") && num(o.get("bracketStop")) > 0;
                if (has(o, "bracketTake") && num(o.get("bracketTake")) > 0) {
                    double tk = num(o.get("bracketTake")) * scale;
                    takeAt = tk;
                    ib.place(c, Broker.NewOrder.of("SELL", "LMT", qty, roundTo(tk, tt.at(tk), "up"), 0, stopRef + "T-" + today, "DAY").child(id, !hasStop));
                    how += "; a take-profit at " + g(roundTo(tk, tt.at(tk), "up"));
                }
                if (hasStop) {
                    double sl = num(o.get("bracketStop")) * scale;
                    stopAt = sl;
                    if (has(o, "bracketRebuy") && num(o.get("bracketRebuy")) > 0) rebuyAt = num(o.get("bracketRebuy")) * scale;
                    ib.place(c, Broker.NewOrder.of("SELL", "STP", qty, 0, roundTo(sl, tt.at(sl), "down"), stopRef + "L-" + today, "DAY").child(id, true));
                    how += "; a stop-loss at " + g(roundTo(sl, tt.at(sl), "down"));
                }
                how += " (a bracket: one cancels the other; the rest sold in the closing auction)";
            } else {
                id = ib.place(c, order);
            }
            Broker.Fate f = ib.fate(id, 20);
            if (f.fate().equals("dead") && "GTD".equals(order.tif()) && f.messages().stream().anyMatch(m -> m.contains("GTD") || m.toLowerCase(Locale.ROOT).contains("time in force") || m.contains("TIF"))) {
                f = ib.fate(ib.place(c, Broker.NewOrder.of("BUY", "LMT", qty, order.limit(), 0, ref, "DAY")), 20);
                how += " (a day order: IBKR refused the good-till time)";
            }
            Map<String, Object> plan = new LinkedHashMap<>();
            plan.put("conId", (long) c.conId());
            if (rebuyAt != null) {
                plan.put("bracketRebuy", rebuyAt);
                plan.put("bracketTake", takeAt);
                plan.put("bracketStopAt", stopAt);
                how += "; bought back at " + g(rebuyAt) + " if the stop sells and the price comes back";
            }
            plan.put("qty", qty);
            plan.put("exit", o.getOrDefault("exit", "up"));
            plan.put("exitAbove", o.get("exitAbove") == null ? null : num(o.get("exitAbove")));
            plan.put("days", o.get("days") == null || num(o.get("days")) == 0 ? 5L : (long) num(o.get("days")));
            if (o.get("stopPrice") != null && "open".equals(o.get("entry"))) {
                plan.put("stopPrice", num(o.get("stopPrice")) * scale);
                plan.put("scale", scale);
            }
            if (o.get("rebuyStop") != null) {
                plan.put("rebuyStop", num(o.get("rebuyStop")));
                plan.put("rebuyStopRel", o.get("rebuyStopRel") == null ? null : num(o.get("rebuyStopRel")));
                plan.put("rebuyTrail", Boolean.TRUE.equals(o.get("rebuyTrail")));
            }
            if (has(o, "sigma") && num(o.get("sigma")) > 0) plan.put("sigma", num(o.get("sigma")));
            map("pending").put(sym, plan);
            Map<String, Object> kept = new LinkedHashMap<>(plan);
            kept.put("placed", today);
            map("plans").put(sym, kept);
            free--;
            lines.add(sym + ": buy " + (long) qty + " " + how + ": " + f.fate() + said(f.messages()));
        }
    }

    private void close() {
        protect();
        // the same-day buy-backs not triggered: cancelled before the closing auction (their take-profits go with them)
        for (Broker.Ord t : ib.openOrders())
            if (t.ref() != null && t.ref().equals(stopRef + "R-" + today) && t.action().equals("BUY") && !t.dead()) {
                ib.cancel(t.orderId());
                lines.add(t.share().symbol() + ": its buy-back not triggered: cancelled");
            }
        Map<String, double[]> got = new LinkedHashMap<>();
        Map<String, Broker.Share> gotShare = new HashMap<>();
        for (Broker.Fill f : ib.fills()) {
            if (ref.equals(f.ref()) && f.side().equals("BOT")) {
                double[] v = got.computeIfAbsent(f.share().symbol(), k -> new double[2]);
                v[0] += f.shares();
                v[1] += f.shares() * f.price();
                gotShare.putIfAbsent(f.share().symbol(), f.share());
            }
        }
        for (Broker.Ord t : ib.openOrders()) if (ref.equals(t.ref()) && t.action().equals("BUY") && !t.dead()) ib.cancel(t.orderId());
        Map<String, Object> pend = asMap(st.get("pending"));
        for (Map.Entry<String, double[]> e : got.entrySet()) {
            String sym = e.getKey();
            double q = e.getValue()[0], v = e.getValue()[1];
            if (today.equals(asMap(map("positions").get(sym)).get("since"))) continue;  // recorded by an earlier run today
            Map<String, Object> plan = asMap(pend.get(sym));
            if (plan.isEmpty()) plan = asMap(map("plans").get(sym));
            Map<String, Object> pos = position(gotShare.get(sym).conId(), q, v / q, plan);
            map("positions").put(sym, pos);
            map("plans").remove(sym);
            lines.add(sym + ": bought " + g(q));
        }
        st.put("pending", new LinkedHashMap<>());
        for (Map.Entry<String, Object> e : map("positions").entrySet()) {
            String sym = e.getKey();
            if (!held.containsKey(sym)) continue;
            Map<String, Object> pos = asMap(e.getValue());
            Broker.Position p = held.get(sym);
            double qty = Math.min(pos.get("qty") != null ? num(pos.get("qty")) : p.qty(), p.qty());
            if (today.equals(pos.get("offered"))) {
                lines.add(sym + ": already offered at this close");
                continue;
            }
            if (today.equals(pos.get("exiting"))) {
                lines.add(sym + ": being sold since the open (the daily update): not offered at the close");
                continue;
            }
            long closes = (pos.get("closes") == null ? 0 : (long) num(pos.get("closes"))) + 1;
            pos.put("closes", closes);
            pos.put("offered", today);
            Broker.Share c = ib.exitShare(p.share());
            if (c == null) {
                lines.add(sym + ": not found at IBKR, NOT OFFERED");
                continue;
            }
            Broker.Ticks ticks = ib.ticks(c);
            long last = pos.get("days") == null || num(pos.get("days")) == 0 ? 5 : (long) num(pos.get("days"));
            if (pos.get("stop") != null && num(pos.get("stop")) != 0 && closes < last) {
                lines.add(setStop(sym, p.share(), qty, num(pos.get("stop")), pos.get("rebuyStop"), pos.get("rebuyTrail")));
            }
            if (closes >= last) {
                cancelStops(sym);
                String[] r = sellOut(ib, c, qty, ref + "-close", true);
                lines.add(sym + ": its last day (" + last + "): " + r[1]);
                continue;
            }
            if (pos.containsKey("exitAbove") && pos.get("exitAbove") == null) {
                lines.add(sym + ": held (" + closes + " of at most " + last + " closes; sold when the strategy drops it)");
                continue;
            }
            double entry = num(pos.get("entry"));
            double tick = ticks.at(entry);
            double level = entry * (1 + (pos.get("exitAbove") == null ? 0 : num(pos.get("exitAbove"))));
            double lim = Math.max(roundTo(entry + tick, tick, "up"), roundTo(level, ticks.at(level), "up"));
            String how = "in the closing auction only at or above its exit level (LOC, close " + closes + " of " + last + ")";
            Broker.Fate f = ib.fate(ib.place(c, Broker.NewOrder.of("SELL", "LOC", qty, lim, 0, ref + "-close", "DAY")), 20);
            List<String> msgs = f.messages();
            String fate = f.fate();
            if (fate.equals("dead") && msgs.stream().anyMatch(m -> m.startsWith("387") || m.contains("Error 387"))) {
                Broker.Fate f2 = ib.fate(ib.place(c, Broker.NewOrder.of("SELL", "LMT", qty, lim, 0, ref + "-close", "DAY")), 20);
                how += " refused (IBKR " + msgs.get(0).split(":")[0] + ": no LOC here); a limit at its exit level for the rest of the day instead";
                fate = f2.fate();
                msgs = f2.messages();
            }
            lines.add(sym + ": sell " + g(qty) + " " + how + ": " + fate + said(msgs));
        }
    }
}
