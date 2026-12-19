package tessera.spark;

import java.io.IOException;
import java.io.InputStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;

public final class TesseraNative {
  static {
    String path = System.getProperty("tessera.jni");
    System.load(path != null ? path : bundled());
  }

  private static String bundled() {
    String os = System.getProperty("os.name").toLowerCase().startsWith("mac") ? "darwin" : "linux";
    String arch = System.getProperty("os.arch");
    String lib = os.equals("darwin") ? "libtessera_jni.dylib" : "libtessera_jni.so";
    String res = "/tessera/native/" + os + "-" + (arch.equals("amd64") ? "x86_64" : arch) + "/" + lib;
    try (InputStream in = TesseraNative.class.getResourceAsStream(res)) {
      if (in == null) {
        throw new UnsatisfiedLinkError("tessera: the jar has no " + res + " for this platform; set -Dtessera.jni");
      }
      Path tmp = Files.createTempFile("tessera_jni", lib.substring(lib.lastIndexOf('.')));
      tmp.toFile().deleteOnExit();
      Files.copy(in, tmp, StandardCopyOption.REPLACE_EXISTING);
      return tmp.toString();
    } catch (IOException e) {
      throw new UnsatisfiedLinkError("tessera: cannot extract " + res + ": " + e.getMessage());
    }
  }

  private TesseraNative() {}

  public static native int apiVersion();

  public static native boolean supported();

  public static native String version();

  public static native long create(boolean hasValue);

  public static native long createCross(boolean hasValue);

  public static native int addY(long h, long[] k, long[] y, double[] w, int n);

  public static native int add(long h, long[] k, long[] x, double[] v, int n);

  public static native int addI64(long h, long[] k, long[] x, long[] v, int n);

  public static native int addYI64(long h, long[] k, long[] y, long[] w, int n);

  public static native int overflow(long h, int productBits, int sumBits);

  public static native long dictNew();

  public static native int dictCode(long d, byte[] bytes, int[] offs, int n, long[] out);

  public static native void dictFree(long d);

  public static native void setXDict(long h, long d);

  public static native byte[] xStringBytes(long h);

  public static native long[] xStringOffsets(long h);

  public static native void setYDict(long h, long d);

  public static native byte[] yStringBytes(long h);

  public static native long[] yStringOffsets(long h);

  public static native String run(long h, int mode, boolean col0Smaller, long minValue, long topk, int threads,
                                  long frontier, boolean verbose);

  public static native int lastStatus();

  public static native void cancel(long h);
  public static native void setSimilarity(long h, int measure, double minSim);
  public static native void setDistinctKeys(long h, boolean on);
  public static native void setGroupTop(long h, long k, int of);
  public static native void setSumLimit(long h, double limit);
  public static native void setMany(long h, int nSums, int pairOp);
  public static native void setManyInt(long h, int m, boolean on);
  public static native void setManyOp(long h, int m, int op);
  public static native void setManyCombine(long h, int m, int how);
  public static native void setManyDistinct(long h, int m, int of);
  public static native void setManyDict(long h, int m, long d, int of);

  public static native byte[] dictStringBytes(long d);

  public static native long[] dictStringOffsets(long d);
  public static native int manyOverflow(long h, int m, int productBits, int sumBits);
  public static native int stat(int op, long n, long[] sums, double[] value);
  public static native int addMany2(long h, boolean second, long[] k, long[] x, double[] values, long[] iv, long[] nulls, int n,
                                    int m);
  public static native int nextMany2(long h, long[] x0, long[] x1, long[] cnt, double[] sums, long[] isums, long[] nulls, int m);
  public static native void setManyOuter(long h, long group, long nulls);
  public static native void setManyOuterValues(long h, double[] values, long[] iv);
  public static native void setManyRowErrors(long h, boolean on);
  public static native int floatErrors(long h);
  public static native int addManyNullKey(long h, long[] x, double[] values, long[] iv, long[] nulls, int n, int m);
  public static native void setManyRowFilter(long h, int op);
  public static native void setManyRowFilters(long h, int[] ops);
  public static native int addManyFilter(long h, boolean second, long[] f, int n);

  public static native int next(long h, long[] x0, long[] x1, long[] vi, double[] vd);
  public static native int next2(long h, long[] x0, long[] x1, long[] cnt, long[] vi, double[] vd);
  public static native int next128(long h, long[] x0, long[] x1, long[] hi, long[] lo);
  public static native int next2Wide(long h, long[] x0, long[] x1, long[] cnt, long[] hi, long[] lo, double[] vd);
  public static native void setTwo(long h, boolean on);
  public static native void setPairFilter(long h, Object filter, int productBits);

  public static native boolean general(long h);

  public static native void free(long h);
}
