// SPDX-License-Identifier: Apache-2.0
package org.example.andarium.biometricprobe;

import android.os.IBinder;
import android.os.Parcel;
import android.os.RemoteException;

import org.json.JSONException;
import org.json.JSONObject;

import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;

/**
 * A caller of the two Binder services of the fingerprint sensor: the AIDL HAL
 * android.hardware.biometrics.fingerprint.IFingerprint/default and the vendor-local KeyMint interface
 * kernarium.fingerprint.IFingerprintTokens/default. For each it reports, as separate words,
 *
 * <ul>
 * <li>the lookup: "found", "null" (the service manager gave nothing: the service is absent, or the policy denied the
 *     find) or "api-unreachable" (the platform did not let this process reach the lookup call at all);
 * <li>a dispatched call (the lookup found the service, and valid-shaped arguments were sent): "denied" for the
 *     exception code EX_SECURITY the services return to any caller that is not AID_SYSTEM, "ok" for a call that ran,
 *     "exception:N" for any other exception code the reply carries, "transport:CLASS" when the transaction itself
 *     failed (the exception class: a call the policy refuses at the binder driver is a failed transaction, which
 *     Java throws as DeadObjectException, or SecurityException for a permission error), "unknown-transaction" when
 *     the service did not know the transaction code (transact() returned false), "empty-reply" for a reply that
 *     holds no status, "not-run" when there was nothing to call.
 * </ul>
 *
 * <p>It runs as the shell (`CLASSPATH=APK app_process /system/bin org.example.andarium.biometricprobe.CallerProbe`
 * from `adb shell`, which prints one JSON line), and in an ordinary application's uid through the activity's
 * "callers" command. Hidden API: the lookup is `android.os.ServiceManager.checkService(String)` by reflection, an
 * unsupported (greylisted) call that is open to a shell process and to an application on an image whose hidden API
 * policy lets the call through; the application copy reports "api-unreachable" where it does not, and a runner must
 * never read that as a policy result. The transaction codes and the argument layout are the AIDL's, written by hand
 * with the Parcel API (no generated code is available to an application): IFingerprint 1 getSensorProps() and 2
 * createSession(int, int, binder); IFingerprintTokens 1 verifyPasswordToken(HardwareAuthToken, long) and 2
 * mintFingerprintToken(long, long, long).
 */
public final class CallerProbe {
    static final String SENSOR_SERVICE = "android.hardware.biometrics.fingerprint.IFingerprint/default";
    static final String SENSOR_DESCRIPTOR = "android.hardware.biometrics.fingerprint.IFingerprint";
    static final String TOKENS_SERVICE = "kernarium.fingerprint.IFingerprintTokens/default";
    static final String TOKENS_DESCRIPTOR = "kernarium.fingerprint.IFingerprintTokens";
    private static final int FIRST_CALL = IBinder.FIRST_CALL_TRANSACTION;
    private static final int EX_SECURITY = -1;
    private static final int EX_NONE = 0;
    private static final int PASSWORD = 1;

    private CallerProbe() {
    }

    /** `app_process` entry: one JSON line on standard output. */
    public static void main(String[] args) throws JSONException {
        System.out.println(run().toString());
    }

    /** Looks both services up and calls every method of each that the lookup reaches. */
    public static JSONObject run() throws JSONException {
        JSONObject out = new JSONObject();
        out.put("uid", android.os.Process.myUid());
        out.put("sensor", probe(SENSOR_SERVICE, SENSOR_DESCRIPTOR, new String[] {"getSensorProps", "createSession"}));
        out.put("tokens", probe(TOKENS_SERVICE, TOKENS_DESCRIPTOR,
                new String[] {"verifyPasswordToken", "mintFingerprintToken"}));
        return out;
    }

    private static JSONObject probe(String service, String descriptor, String[] methods) throws JSONException {
        JSONObject out = new JSONObject();
        out.put("service", service);
        IBinder binder = null;
        try {
            binder = lookup(service);
            out.put("lookup", binder == null ? "null" : "found");
        } catch (ReflectiveOperationException | RuntimeException problem) {
            out.put("lookup", "api-unreachable");
            out.put("lookupError", problem.getClass().getSimpleName());
        }
        JSONObject calls = new JSONObject();
        for (int i = 0; i < methods.length; i++) {
            calls.put(methods[i], binder == null ? "not-run" : dispatch(binder, descriptor, FIRST_CALL + i,
                    methods[i]));
        }
        out.put("calls", calls);
        return out;
    }

    private static IBinder lookup(String service) throws ReflectiveOperationException {
        Class<?> manager = Class.forName("android.os.ServiceManager");
        Method check = manager.getMethod("checkService", String.class);
        try {
            return (IBinder) check.invoke(null, service);
        } catch (InvocationTargetException problem) {
            throw new IllegalStateException(problem.getCause());
        }
    }

    private static String dispatch(IBinder binder, String descriptor, int code, String method) {
        Parcel data = Parcel.obtain();
        Parcel reply = Parcel.obtain();
        try {
            data.writeInterfaceToken(descriptor);
            writeArguments(data, method);
            if (!binder.transact(code, data, reply, 0)) {
                return "unknown-transaction";
            }
            if (reply.dataAvail() < 4) {
                return "empty-reply";
            }
            int exception = reply.readInt();
            if (exception == EX_NONE) {
                return "ok";
            }
            return exception == EX_SECURITY ? "denied" : "exception:" + exception;
        } catch (RemoteException | RuntimeException problem) {
            return "transport:" + problem.getClass().getSimpleName();
        } finally {
            data.recycle();
            reply.recycle();
        }
    }

    /** The arguments of `method` in the layout the generated stubs read: valid in shape, meaningless in value. */
    private static void writeArguments(Parcel data, String method) {
        switch (method) {
            case "createSession":
                data.writeInt(1); // sensorId
                data.writeInt(0); // userId
                data.writeStrongBinder(null); // ISessionCallback
                break;
            case "verifyPasswordToken":
                writeToken(data);
                data.writeLong(1L); // expectedChallenge
                break;
            case "mintFingerprintToken":
                data.writeLong(1L); // secureUserId
                data.writeLong(1L); // authenticatorId
                data.writeLong(1L); // operationId
                break;
            default:
                break; // getSensorProps() has no arguments
        }
    }

    /** A HardwareAuthToken as an `in` parameter: the non-null marker, then the parcelable with its size prefix. */
    private static void writeToken(Parcel data) {
        data.writeInt(1);
        int start = data.dataPosition();
        data.writeInt(0);
        data.writeLong(1L); // challenge
        data.writeLong(1L); // userId
        data.writeLong(1L); // authenticatorId
        data.writeInt(PASSWORD); // authenticatorType
        data.writeInt(1); // timestamp: non-null marker
        int timestamp = data.dataPosition();
        data.writeInt(0);
        data.writeLong(1L); // milliSeconds
        patchSize(data, timestamp);
        data.writeByteArray(new byte[32]); // mac
        patchSize(data, start);
    }

    /** Writes the parcelable's size (from its size field to here) into the field at `start`. */
    private static void patchSize(Parcel data, int start) {
        int end = data.dataPosition();
        data.setDataPosition(start);
        data.writeInt(end - start);
        data.setDataPosition(end);
    }
}
