package net.svrnet.bridge;

import java.util.List;

/**
 * The bridge's side of the live PSAR book (Auto.relay): the program's lines (apps/psar_live, a stand-in here) to the
 * bridge's log, its trades (bought, sold, a stop not placed) and its end to the desk's activity; a program that fails
 * reported as failed.
 */
final class PsarRelayCheck {
    static void check(boolean ok, Object why) {
        if (!ok) throw new AssertionError(String.valueOf(why));
    }

    static List<Auto.Action> run(String script) throws Exception {
        Auto.LAST.clear();
        Process p = new ProcessBuilder("sh", "-c", script).redirectErrorStream(true).start();
        Auto.relay("US", p);
        return Auto.last();
    }

    public static void main(String[] args) throws Exception {
        List<Auto.Action> a = run("echo 'US PSAR: 2 shares through the kernels and the orders in 3 ms; 0 held'; "
                + "echo 'US PSAR: AAA: bought at the market (33, the SAR 0.001 turned up; worth 0.4% after costs), its stop 181.17 with it'; "
                + "echo 'US PSAR: BBB: NO STOP (not placed)'; echo 'US PSAR: AAA: sold by its stop'; echo 'US PSAR: session over: 0 held, their GTC stops working'");
        check(a.size() == 4, a);
        check(a.stream().allMatch(x -> x.market().equals("US") && x.action().equals("psar")), a);
        check(a.get(3).summary().contains("AAA: bought") && a.get(3).ok() && a.get(1).summary().contains("sold by its stop") && a.get(0).summary().contains("session over"), a);
        check(!a.get(2).ok() && a.get(2).summary().contains("NO STOP"), "a stop not placed is reported as a failure: " + a);
        List<Auto.Action> b = run("echo 'US PSAR: not connected'; exit 3");
        check(b.size() == 1 && !b.get(0).ok() && b.get(0).summary().contains("exit 3"), b);
        System.out.println("PSAR relay: the program's trades and its end on the desk's activity, a stop not placed and a failed program reported as failed; OK");
    }
}
