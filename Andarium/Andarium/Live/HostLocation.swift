// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import CoreLocation
import Foundation

/// The device's position, read from Core Location for the guest's GNSS
/// receiver. It reads only while the session says so (`LocationSession`), at
/// the best accuracy and with no distance filter, in the foreground, and never
/// asks for background access: no Always authorization, no background mode and
/// no background activity session.
///
/// Each reading of the session (`LocationStream`) gets a location manager of
/// its own, with a delegate of its own that hands whatever the manager
/// delivers to that stream alone. Discarding the stream drops the manager and
/// its delegate, so a position still on its way from an earlier reading goes
/// nowhere. The access (`SystemLocationAccess`) has a manager that is never
/// started: it only reports what iOS allows.
@MainActor
final class HostLocation: LocationUpdates {
    let access: SystemLocationAccess
    private let makeManager: @MainActor () -> CLLocationManager
    private var reader: Reader?

    init(
        access: SystemLocationAccess? = nil,
        makeManager: @escaping @MainActor () -> CLLocationManager = { CLLocationManager() }
    ) {
        self.access = access ?? SystemLocationAccess()
        self.makeManager = makeManager
    }

    func start(_ stream: LocationStream) {
        if let reader, reader.stream === stream {
            reader.manager.startUpdatingLocation()
            return
        }
        discard()
        let reader = Reader(stream: stream, manager: makeManager())
        self.reader = reader
        reader.manager.startUpdatingLocation()
    }

    func stop() {
        reader?.manager.stopUpdatingLocation()
    }

    func discard() {
        reader?.end()
        reader = nil
    }

    /// What the session needs from an error of the manager: iOS refused, or
    /// cannot place the device now. Any other error is about something the
    /// session does not ask for.
    static func failure(from error: Error) -> LocationFailure? {
        guard let code = (error as? CLError)?.code else { return nil }
        switch code {
        case .denied: return .denied
        case .locationUnknown, .network: return .unavailable
        default: return nil
        }
    }

    /// The fix a position makes. It is not tagged: the class of a position is
    /// the grant of the reading that received it, which the session gives it.
    static func fix(from location: CLLocation) -> LocationFix? {
        LocationFix(
            LocationReading(
                timestamp: location.timestamp, latitude: location.coordinate.latitude,
                longitude: location.coordinate.longitude, altitude: location.altitude,
                ellipsoidalAltitude: location.ellipsoidalAltitude,
                horizontalAccuracy: location.horizontalAccuracy, verticalAccuracy: location.verticalAccuracy,
                speed: location.speed, speedAccuracy: location.speedAccuracy, course: location.course,
                courseAccuracy: location.courseAccuracy),
            approximate: false)
    }

    /// One reading's manager and the delegate that ties what it delivers to
    /// the reading's stream.
    private final class Reader: NSObject, CLLocationManagerDelegate {
        let stream: LocationStream
        let manager: CLLocationManager
        private var ended = false

        @MainActor init(stream: LocationStream, manager: CLLocationManager) {
            self.stream = stream
            self.manager = manager
            super.init()
            manager.delegate = self
            manager.desiredAccuracy = kCLLocationAccuracyBest
            manager.distanceFilter = kCLDistanceFilterNone
            // A device that stands still must not stop the positions. A
            // position that stays unchanged is simply not delivered again: the
            // guest's receiver holds the newest one (`LocationSession`).
            manager.pausesLocationUpdatesAutomatically = false
        }

        @MainActor func end() {
            ended = true
            manager.stopUpdatingLocation()
            manager.delegate = nil
        }

        nonisolated func locationManager(_ manager: CLLocationManager, didUpdateLocations locations: [CLLocation]) {
            MainActor.assumeIsolated {
                // The newest position stands for the batch.
                guard !ended, let newest = locations.last, let fix = HostLocation.fix(from: newest) else { return }
                stream.deliver(fix)
            }
        }

        nonisolated func locationManager(_ manager: CLLocationManager, didFailWithError error: Error) {
            MainActor.assumeIsolated {
                guard !ended, let failure = HostLocation.failure(from: error) else { return }
                stream.failed(failure)
            }
        }
    }
}

/// The guest's GNSS receiver in the runtime: each fix goes in whole, and a
/// clear drops what the receiver holds. The runtime answers -ENODEV when no
/// guest with a receiver runs, which is not an error here.
@MainActor
final class RuntimeLocationSink: LocationSink {
    func report(_ fix: LocationFix) {
        var runtime = Self.runtimeFix(fix)
        _ = kernarium_runtime_loader_report_location(&runtime)
    }

    func clear() {
        _ = kernarium_runtime_loader_report_location(nil)
    }

    /// The runtime's fix for a position: a flag for each field that is valid.
    static func runtimeFix(_ fix: LocationFix) -> kernarium_runtime_location_fix {
        var runtime = kernarium_runtime_location_fix()
        runtime.struct_size = UInt32(MemoryLayout<kernarium_runtime_location_fix>.size)
        runtime.utc_ns = fix.utcNanoseconds
        runtime.latitude = fix.latitude
        runtime.longitude = fix.longitude
        var flags: UInt32 = fix.approximate ? UInt32(KERNARIUM_RUNTIME_LOCATION_APPROXIMATE) : 0
        func set(_ value: Double?, _ flag: Int, _ field: inout Double) {
            guard let value else { return }
            field = value
            flags |= UInt32(flag)
        }
        set(fix.altitude, Int(KERNARIUM_RUNTIME_LOCATION_HAS_ALTITUDE), &runtime.altitude)
        set(fix.ellipsoidalAltitude, Int(KERNARIUM_RUNTIME_LOCATION_HAS_ELLIPSOIDAL_ALTITUDE), &runtime.ellipsoidal_altitude)
        set(fix.horizontalAccuracy, Int(KERNARIUM_RUNTIME_LOCATION_HAS_HORIZONTAL_ACCURACY), &runtime.horizontal_accuracy)
        set(fix.verticalAccuracy, Int(KERNARIUM_RUNTIME_LOCATION_HAS_VERTICAL_ACCURACY), &runtime.vertical_accuracy)
        set(fix.speed, Int(KERNARIUM_RUNTIME_LOCATION_HAS_SPEED), &runtime.speed)
        set(fix.speedAccuracy, Int(KERNARIUM_RUNTIME_LOCATION_HAS_SPEED_ACCURACY), &runtime.speed_accuracy)
        set(fix.course, Int(KERNARIUM_RUNTIME_LOCATION_HAS_COURSE), &runtime.course)
        set(fix.courseAccuracy, Int(KERNARIUM_RUNTIME_LOCATION_HAS_COURSE_ACCURACY), &runtime.course_accuracy)
        runtime.flags = flags
        return runtime
    }
}
