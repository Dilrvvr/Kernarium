// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The words of the key store's screens: the Set Up and Repair texts are localized, the rest plain drafts.
public enum KeyStoreWords {
    /// The language the localized words are looked up in: the device's, unless a preview or a test
    /// names another for the code it runs.
    @TaskLocal static var locale = Locale.current

    /// The package's strings.
    private static let resources = LocalizedStringResource.BundleDescription.atURL(Bundle.module.bundleURL)

    // T22: the virtual machine's data is here and its settings are missing.
    public static var incompleteTitle: String {
        String(
            localized: LocalizedStringResource(
                "Virtual Machine Settings Missing", locale: locale, bundle: resources,
                comment: "Title of the alert at Set Up when the virtual machine's data is in its folder and its settings are missing."))
    }
    public static var incompleteBody: String {
        String(
            localized: LocalizedStringResource(
                "The virtual machine's data is here, but its settings are missing. Repair keeps the data and writes new settings.", locale: locale, bundle: resources,
                comment: "Body of that alert. Repair is the name of its first button."))
    }
    public static var repairButton: String {
        String(
            localized: LocalizedStringResource(
                "Repair", locale: locale, bundle: resources,
                comment: "Button of that alert: it keeps the data and writes new settings."))
    }
    public static var eraseButton: String {
        String(
            localized: LocalizedStringResource(
                "Erase Virtual Machine", locale: locale, bundle: resources,
                comment: "Destructive button of that alert: it erases the virtual machine."))
    }
    public static var notNowButton: String {
        String(
            localized: LocalizedStringResource(
                "Not Now", locale: locale, bundle: resources,
                comment: "Button that closes the alert and changes nothing."))
    }

    // T22b: the folder cannot be listed.
    public static var unreadableTitle: String {
        String(
            localized: LocalizedStringResource(
                "Virtual Machine Folder Unreadable", locale: locale, bundle: resources,
                comment: "Title of the alert at Set Up when the virtual machine's folder cannot be read."))
    }
    public static var unreadableBody: String {
        String(
            localized: LocalizedStringResource(
                "The virtual machine's folder can't be read right now. Nothing was changed.", locale: locale, bundle: resources,
                comment: "Body of that alert. Nothing was changed."))
    }
    public static var tryAgainButton: String {
        String(
            localized: LocalizedStringResource(
                "Try Again", locale: locale, bundle: resources,
                comment: "Button of that alert: it reads the folder again."))
    }

    // T22c: a disk of the first release is in the folder.
    public static var earlierVersionTitle: String {
        String(
            localized: LocalizedStringResource(
                "Virtual Machine from an Earlier Version", locale: locale, bundle: resources,
                comment: "Title of the alert at Set Up when the folder holds a virtual machine made by the first release."))
    }
    public static var earlierVersionBody: String {
        String(
            localized: LocalizedStringResource(
                "This virtual machine was made by an earlier version and can't be started by this one. Erase it to set up a new one, or copy it off first with the Files app.", locale: locale, bundle: resources,
                comment: "Body of that alert. Files is the name of Apple's app; it is how the person copies the virtual machine out."))
    }

    // The busy overlay and the failure alert of Repair (not in the design's list).
    public static var repairingTitle: String {
        String(
            localized: LocalizedStringResource(
                "Repairing virtual machine", locale: locale, bundle: resources,
                comment: "Title of the busy overlay while Repair writes new settings."))
    }
    public static var repairingDetail: String {
        String(
            localized: LocalizedStringResource(
                "Writing new settings for the virtual machine's data.", locale: locale, bundle: resources,
                comment: "Detail line of the busy overlay while Repair writes new settings."))
    }
    public static var repairFailure: String {
        String(
            localized: LocalizedStringResource(
                "The virtual machine could not be repaired", locale: locale, bundle: resources,
                comment: "Title of the alert when Repair fails."))
    }

    // A removal the guard refused (a programming error, never shown to the person).
    public static var removalRefused: String {
        String(
            localized: LocalizedStringResource(
                "A file of the virtual machine was not removed.", locale: locale, bundle: resources,
                comment: "Text of a refused removal of a file of the virtual machine: a programming error, never expected to be shown."))
    }

    // Repair over files it cannot size or inspect (not in the design's list).
    public static var existingFilesUnusableBody: String {
        String(
            localized: LocalizedStringResource(
                "The virtual machine's files can't be read as they are, so new settings were not written. Nothing was changed.", locale: locale, bundle: resources,
                comment: "Body of the alert when Repair cannot read the virtual machine's files as they are. Nothing was changed."))
    }

    // Repair on settings that are there already (not in the design's list).
    public static var settingsExistBody: String {
        String(
            localized: LocalizedStringResource(
                "This virtual machine's settings are already here.", locale: locale, bundle: resources,
                comment: "Body of the alert when Repair finds the settings already there."))
    }

    // What the person reads when a key store operation ends without its effect (DRAFT).
    /// The name of the snapshot a lock takes first.
    public static let snapshotBeforeLocking = "Before locking keys"
    public static let operationUnfinished = "The last change to the virtual machine's keys is not finished."
    public static let wrongCode = "That recovery code does not open this virtual machine's keys."
    public static let keysNotChecked = "The new keys could not be checked, so nothing was changed."
    public static let needsCode = "Enter the recovery code to use this virtual machine's keys on this device."
    public static let keyFilesWithoutIndex = "Keys of an earlier setup are in the folder, but their index is missing."
    public static let keyStoreDamaged = "The virtual machine's key files are damaged."
    /// What a record's lock reads as when it is of a kind this version does not know.
    public static let keyStoreOfUnknownKind = "This virtual machine's key store is of a kind Andarium does not know."

    // The settings are there and cannot be read, found at launch.
    public static var unreadableSettingsTitle: String {
        String(
            localized: LocalizedStringResource(
                "Virtual machine settings can’t be read", locale: locale, bundle: resources,
                comment: "Title of the alert at launch when the virtual machine's settings file cannot be read."))
    }
    public static var unreadableSettingsBody: String {
        String(
            localized: LocalizedStringResource(
                "Repair keeps your data and writes new settings, or erase the virtual machine to start over.",
                locale: locale, bundle: resources,
                comment:
                    "Text of the alert at launch when the virtual machine's settings file cannot be read. Repair and Erase Virtual Machine are its buttons."
            ))
    }

    /// The title and body of the refusal the application shows at Set Up, or
    /// at launch for `unreadableSettings`.
    public static func words(for refusal: SetUpRefusal) -> (title: String, body: String) {
        switch refusal {
        case .incompleteStorage: (incompleteTitle, incompleteBody)
        case .unreadableFolder: (unreadableTitle, unreadableBody)
        case .firstReleaseDisk: (earlierVersionTitle, earlierVersionBody)
        case .unreadableSettings: (unreadableSettingsTitle, unreadableSettingsBody)
        }
    }
}
