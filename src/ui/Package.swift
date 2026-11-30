// swift-tools-version:5.10
// UserZFS — macOS administration app for userzfsd (pure Swift).

import PackageDescription

let package = Package(
    name: "UserZFS",
    platforms: [.macOS(.v14)],
    products: [
        .executable(name: "UserZFS", targets: ["UserZFS"]),
        .executable(name: "userzfs-ui-probe", targets: ["UserZFSProbe"]),
        .library(name: "UserZFSKit", targets: ["UserZFSKit"]),
    ],
    targets: [
        .target(name: "CUserZFSD"),
        .target(name: "UserZFSKit", dependencies: ["CUserZFSD"]),
        .executableTarget(name: "UserZFS", dependencies: ["UserZFSKit"]),
        .executableTarget(name: "UserZFSProbe", dependencies: ["UserZFSKit"]),
        .testTarget(name: "UserZFSKitTests", dependencies: ["UserZFSKit"]),
    ]
)
