// swift-tools-version: 5.9
import PackageDescription

let package = Package(
    name: "AllocWarden",
    platforms: [
        .iOS(.v16),
        .macOS(.v13),
        .tvOS(.v16),
        .watchOS(.v9),
        .visionOS(.v1),
    ],
    products: [
        .library(
            name: "AllocWarden",
            targets: ["AllocWarden"]
        ),
        .library(
            name: "CAllocWarden",
            targets: ["CAllocWarden"]
        ),
    ],
    targets: [
        .target(
            name: "CAllocWarden",
            path: "src",
            exclude: [
                "alloc_warden/alloc_warden_c.version",
                "alloc_warden/alloc_warden_c.exports",
            ],
            sources: ["alloc_warden"],
            publicHeadersPath: ".",
            cxxSettings: [
                .headerSearchPath("."),
                .define(
                    "ALLOC_WARDEN_HAS_LINUX_MEMORY_PROBE",
                    to: "1",
                    .when(platforms: [.linux, .android])
                ),
                .define(
                    "ALLOC_WARDEN_HAS_APPLE_MEMORY_PROBE",
                    to: "1",
                    .when(platforms: [.macOS, .iOS, .tvOS, .watchOS, .visionOS])
                ),
                .define(
                    "ALLOC_WARDEN_HAS_WINDOWS_MEMORY_PROBE",
                    to: "1",
                    .when(platforms: [.windows])
                ),
            ],
            linkerSettings: [
                .linkedLibrary("pthread", .when(platforms: [.linux])),
            ]
        ),
        .target(
            name: "AllocWarden",
            dependencies: ["CAllocWarden"],
            path: "bindings/swift/Sources/AllocWarden"
        ),
        .testTarget(
            name: "AllocWardenTests",
            dependencies: ["AllocWarden", "CAllocWarden"],
            path: "bindings/swift/Tests/AllocWardenTests"
        ),
    ],
    cxxLanguageStandard: .cxx20
)
