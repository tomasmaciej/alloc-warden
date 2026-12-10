import Dispatch
import Foundation

#if canImport(UIKit) && !os(watchOS)
import UIKit
#endif

private final class ObserverKeyCounter: @unchecked Sendable {
    private let lock = NSLock()
    private var counter: UInt64 = 0

    func nextKey() -> String {
        lock.lock()
        counter &+= 1
        let value = counter
        lock.unlock()
        return "io.github.tomasmaciej.allocwarden.observer.\(value)"
    }
}

private let observerKeyCounter = ObserverKeyCounter()

/// Offloads memory pressure and app lifecycle events onto an internal serial dispatch queue.
///
/// Platform behavior when `observeSystemEvents == true`:
/// - On all Apple platforms (`macOS`, `iOS`, `tvOS`, `watchOS`, `visionOS`), subscribes to
///   `DispatchSource.makeMemoryPressureSource` for `.warning` and `.critical` pressure events.
/// - On `UIKit` platforms (`iOS`, `tvOS`, `visionOS`), additionally subscribes to
///   `UIApplication.didEnterBackgroundNotification` and
///   `UIApplication.willEnterForegroundNotification` (memory warnings come solely from
///   `DispatchSourceMemoryPressure` to avoid duplicate trims).
/// - On `macOS`, `watchOS`, and Linux, forward background/foreground transitions manually via
///   `post(.background)` and `postForeground()`.
///
/// Call `close()` or `closeAndDrain()` before tearing down the underlying `ResourceManager`.
/// Passing a concurrent `queue` is safe: work is serialized through an internal serial queue
/// targeting `queue`. Do not call `closeAndDrain()` on the Main Thread if `queue` is `.main`.
public final class AppleMemoryObserver: @unchecked Sendable {
    private let controller: AppleMemoryTrimController
    private let serialQueue: DispatchQueue
    private let onReport: (@Sendable (AppleMemoryReport) -> Void)?
    private let onError: (@Sendable (any Error) -> Void)?
    private let threadKey: String
    private let condition = NSCondition()
    private var closed: Bool = false
    private var inFlightCount: Int = 0

    #if os(macOS) || os(iOS) || os(tvOS) || os(watchOS) || os(visionOS)
    private var pressureSource: DispatchSourceMemoryPressure?
    #endif

    #if canImport(UIKit) && !os(watchOS)
    private var notificationTokens: [NSObjectProtocol] = []
    #endif

    public init(
        controller: AppleMemoryTrimController,
        queue: DispatchQueue = DispatchQueue(
            label: "io.github.tomasmaciej.allocwarden.memory-observer",
            qos: .utility
        ),
        observeSystemEvents: Bool = true,
        onReport: (@Sendable (AppleMemoryReport) -> Void)? = nil,
        onError: (@Sendable (any Error) -> Void)? = nil
    ) {
        self.controller = controller
        self.serialQueue = DispatchQueue(
            label: "io.github.tomasmaciej.allocwarden.memory-observer.serial",
            target: queue
        )
        self.onReport = onReport
        self.onError = onError
        self.threadKey = observerKeyCounter.nextKey()

        if observeSystemEvents {
            installSystemObservers()
        }
    }

    public var isClosed: Bool {
        condition.lock()
        let value = closed
        condition.unlock()
        return value
    }

    internal static func decodeMemoryPressureMask(
        isCritical: Bool,
        isWarning: Bool
    ) -> AppleMemoryEvent? {
        if isCritical {
            return .critical
        }
        if isWarning {
            return .warning
        }
        return nil
    }

    public func post(_ event: AppleMemoryEvent) {
        enqueueWork { [weak self] in
            guard let self else { return }
            self.runEvent(event)
        }
    }

    public func postForeground() {
        enqueueWork { [weak self] in
            guard let self else { return }
            self.runForeground()
        }
    }

    public func close() {
        condition.lock()
        if closed {
            condition.unlock()
            return
        }
        closed = true

        #if os(macOS) || os(iOS) || os(tvOS) || os(watchOS) || os(visionOS)
        let source = pressureSource
        pressureSource = nil
        #endif

        #if canImport(UIKit) && !os(watchOS)
        let tokens = notificationTokens
        notificationTokens.removeAll()
        #endif

        condition.unlock()

        #if os(macOS) || os(iOS) || os(tvOS) || os(watchOS) || os(visionOS)
        source?.cancel()
        #endif

        #if canImport(UIKit) && !os(watchOS)
        for token in tokens {
            NotificationCenter.default.removeObserver(token)
        }
        #endif
    }

    /// Closes the observer and waits until all previously enqueued work has finished.
    ///
    /// Safe to invoke re-entrantly from inside `onReport` or `onError` (returns immediately
    /// after closing without deadlocking).
    public func closeAndDrain() {
        close()
        if Thread.current.threadDictionary[threadKey] != nil {
            return
        }
        condition.lock()
        while inFlightCount > 0 {
            condition.wait()
        }
        condition.unlock()
    }

    deinit {
        close()
    }

    private func enqueueWork(_ work: @escaping @Sendable () -> Void) {
        condition.lock()
        if closed {
            condition.unlock()
            return
        }
        inFlightCount += 1
        condition.unlock()

        serialQueue.async {
            let dict = Thread.current.threadDictionary
            dict[self.threadKey] = true
            defer {
                dict.removeObject(forKey: self.threadKey)
                self.condition.lock()
                self.inFlightCount -= 1
                if self.closed && self.inFlightCount == 0 {
                    self.condition.broadcast()
                }
                self.condition.unlock()
            }
            if !self.isClosed {
                work()
            }
        }
    }

    private func runEvent(_ event: AppleMemoryEvent) {
        do {
            let report = try controller.onMemoryEvent(event)
            if !isClosed {
                onReport?(report)
            }
        } catch {
            if !isClosed {
                onError?(error)
            }
        }
    }

    private func runForeground() {
        do {
            _ = try controller.onAppForegrounded()
        } catch {
            if !isClosed {
                onError?(error)
            }
        }
    }

    private func installSystemObservers() {
        if isClosed {
            return
        }

        #if os(macOS) || os(iOS) || os(tvOS) || os(watchOS) || os(visionOS)
        let source = DispatchSource.makeMemoryPressureSource(
            eventMask: [.warning, .critical],
            queue: serialQueue
        )
        source.setEventHandler { [weak self] in
            self?.handlePressureSourceEvent()
        }
        condition.lock()
        if !closed {
            pressureSource = source
            condition.unlock()
            source.resume()
        } else {
            condition.unlock()
            // libdispatch requires resuming a newly created suspended source before release.
            source.cancel()
            source.resume()
        }
        #endif

        #if canImport(UIKit) && !os(watchOS)
        let center = NotificationCenter.default
        let backgroundToken = center.addObserver(
            forName: UIApplication.didEnterBackgroundNotification,
            object: nil,
            queue: nil
        ) { [weak self] _ in
            self?.post(.background)
        }
        let foregroundToken = center.addObserver(
            forName: UIApplication.willEnterForegroundNotification,
            object: nil,
            queue: nil
        ) { [weak self] _ in
            self?.postForeground()
        }
        condition.lock()
        if !closed {
            notificationTokens = [backgroundToken, foregroundToken]
            condition.unlock()
        } else {
            condition.unlock()
            center.removeObserver(backgroundToken)
            center.removeObserver(foregroundToken)
        }
        #endif
    }

    #if os(macOS) || os(iOS) || os(tvOS) || os(watchOS) || os(visionOS)
    private func handlePressureSourceEvent() {
        condition.lock()
        if closed {
            condition.unlock()
            return
        }
        let data = pressureSource?.data
        inFlightCount += 1
        condition.unlock()

        let dict = Thread.current.threadDictionary
        dict[threadKey] = true
        defer {
            dict.removeObject(forKey: threadKey)
            condition.lock()
            inFlightCount -= 1
            if closed && inFlightCount == 0 {
                condition.broadcast()
            }
            condition.unlock()
        }

        guard let data,
              let event = Self.decodeMemoryPressureMask(
                  isCritical: data.contains(.critical),
                  isWarning: data.contains(.warning)
              )
        else {
            return
        }
        runEvent(event)
    }
    #endif
}
