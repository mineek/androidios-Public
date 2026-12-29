import java.util.*;

/** What the compiler, the collector and the runtime must get right, with timings. */
public class Hello {
    static class Node { Node left, right; int v; Node(int d) { v = d; if (d > 0) { left = new Node(d - 1); right = new Node(d - 1); } } int sum() { return v + (left == null ? 0 : left.sum() + right.sum()); } }
    interface Shape { double area(); }
    record Square(double s) implements Shape { public double area() { return s * s; } }
    record Circle(double r) implements Shape { public double area() { return 3 * r * r; } }

    static int sieve(int n) { boolean[] c = new boolean[n + 1]; int k = 0; for (int i = 2; i <= n; i++) { if (c[i]) continue; k++; for (long j = (long) i * i; j <= n; j += i) c[(int) j] = true; } return k; }
    static long trees() { long s = 0; for (int i = 0; i < 40; i++) s += new Node(16).sum(); return s; }
    static double shapes() { Shape[] a = new Shape[1000]; for (int i = 0; i < a.length; i++) a[i] = i % 2 == 0 ? new Square(i) : new Circle(i); double s = 0; for (int k = 0; k < 20000; k++) for (Shape x : a) s += x.area(); return s; }
    static int maps() { HashMap<String, Integer> m = new HashMap<>(); for (int i = 0; i < 300000; i++) m.merge("k" + i % 5000, 1, Integer::sum); return m.size() + m.get("k42"); }
    static int nulls() { int n = 0; Node[] a = new Node[3]; for (int i = 0; i < 1000; i++) try { n += a[i % 3].v; } catch (NullPointerException e) { n++; } return n; }
    static int threads() throws Exception { final int[] n = {0}; Thread[] t = new Thread[8]; for (int i = 0; i < t.length; i++) { t[i] = new Thread(() -> { for (int k = 0; k < 20000; k++) synchronized (n) { n[0]++; } }); t[i].start(); } for (Thread x : t) x.join(); return n[0]; }
    static void run(String name, java.util.concurrent.Callable<?> c) throws Exception { for (int i = 0; i < 2; i++) { long t = System.nanoTime(); Object r = c.call(); if (i == 1) System.out.printf("%-8s %-24s %7.1f ms%n", name, r, (System.nanoTime() - t) / 1e6); } }

    public static void main(String[] args) throws Exception {
        System.out.println("Hello from " + System.getProperty("java.vm.name") + " " + System.getProperty("java.vm.version") + ", " + System.getProperty("os.arch"));
        run("sieve", () -> sieve(5_000_000)); run("trees", Hello::trees); run("shapes", Hello::shapes);
        run("maps", Hello::maps); run("nulls", Hello::nulls); run("threads", Hello::threads);
        System.gc();
        Object[] keep = new Object[100]; for (int i = 0; i < 20000; i++) keep[i % 100] = new byte[10000];
        run("strings", () -> { StringBuilder b = new StringBuilder(); for (int i = 0; i < 100000; i++) b.append(i).append(','); return b.toString().split(",").length; });
        System.out.println("done");
    }
}
