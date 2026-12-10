import Dispatch
import Foundation

#if canImport(UIKit) && !os(watchOS)
import UIKit
#endif

public final class AppleMemoryObserver: @unchecked Sendable {
    private let controller: AppleMemoryTrimController
    private let queue: DispatchQueue
    private let onReport: (@Sendable (AppleMemoryReport) -> Void)?
    private let onError: (@Sendable (any Error) -> Void)?
    private let lock = NSLock()
    private var closed: Bool = false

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
        self.queue = queue
        self.onReport = onReport
        self.onError = onError

        if observeSystemEvents {
            installSystemObservers()
        }
    }

    public var isClosed: Bool {
        lock.lock()
        let value = closed
        lock.unlock()
        return value
    }

    public func post(_ event: AppleMemoryEvent) {
        if isClosed {
            return
        }
        queue.async { [weak self] in
            guard let self, !self.isClosed else {
                return
            }
            do {
                let report = try self.controller.onMemoryEvent(event)
                if !self.isClosed {
                    self.onReport?(report)
                }
            } catch let error as AllocWardenError {
                if case .handleClosed = error, self.isClosed {
                    return
                }
                self.onError?(error)
            } catch {
                self.onError?(error)
            }
        }
    }

    public func postForeground() {
        if isClosed {
            return
        }
        queue.async { [weak self] in
            guard let self, !self.isClosed else {
                return
            }
            do {
                _ = try self.controller.onAppForegrounded()
            } catch let error as AllocWardenError {
                if case .handleClosed = error, self.isClosed {
                    return
                }
                self.onError?(error)
            } catch {
                self.onError?(error)
            }
        }
    }

    public func close() {
        lock.lock()
        if closed {
            lock.unlock()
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

        lock.unlock()

        #if os(macOS) || os(iOS) || os(tvOS) || os(watchOS) || os(visionOS)
        source?.cancel()
        #endif

        #if canImport(UIKit) && !os(watchOS)
        for token in tokens {
            NotificationCenter.default.removeObserver(token)
        }
        #endif
    }

    public func closeAndDrain() {
        close()
        queue.sync {}
    }

    deinit {
        close()
    }

    private func installSystemObservers() {
        #if os(macOS) || os(iOS) || os(tvOS) || os(watchOS) || os(visionOS)
        let source = DispatchSource.makeMemoryPressureSource(
            eventMask: [.warning, .critical],
            queue: queue
        )
        source.setEventHandler { [weak self] in
            self?.handlePressureSourceEvent()
        }
        lock.lock()
        if !closed {
            pressureSource = source
            lock.unlock()
            source.resume()
        } else {
            lock.unlock()
            source.cancel()
        }
        #endif

        #if canImport(UIKit) && !os(watchOS)
        let center = NotificationCenter.default
        let warningToken = center.addObserver(
            forName: UIApplication.didReceiveMemoryWarningNotification,
            object: nil,
            queue: nil
        ) { [weak self] _ in
            self?.post(.warning)
        }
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
        lock.lock()
        if !closed {
            notificationTokens = [warningToken, backgroundToken, foregroundToken]
            lock.unlock()
        } else {
            lock.unlock()
            center.removeObserver(warningToken)
            center.removeObserver(backgroundToken)
            center.removeObserver(foregroundToken)
        }
        #endif
    }

    #if os(macOS) || os(iOS) || os(tvOS) || os(watchOS) || os(visionOS)
    private func handlePressureSourceEvent() {
        lock.lock()
        let isStillOpen = !closed
        let data = pressureSource?.data
        lock.unlock()

        guard isStillOpen, let data else {
            return
        }
        let event: AppleMemoryEvent = data.contains(.critical) ? .critical : .warning
        do {
            let report = try controller.onMemoryEvent(event)
            if !isClosed {
                onReport?(report)
            }
        } catch let error as AllocWardenError {
            if case .handleClosed = error, isClosed {
                return
            }
            onError?(error)
        } catch {
            onError?(error)
        }
    }
    #endif
}
