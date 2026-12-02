use super::ValidationReport;

#[cfg(test)]
#[path = "msi_ownership_tests.rs"]
mod native_tests;

pub(super) fn validate(text: &str, report: &mut ValidationReport) {
    let doc = match roxmltree::Document::parse(text) {
        Ok(doc) => doc,
        Err(error) => {
            report
                .errors
                .push(format!("packaging/msi/Package.wxs: invalid XML: {error}"));
            return;
        }
    };
    let find = |tag: &str, attribute: &str, value: &str| {
        let mut matches = doc
            .descendants()
            .filter(|node| node.has_tag_name(tag) && node.attribute(attribute) == Some(value));
        let first = matches.next();
        if matches.next().is_some() {
            None
        } else {
            first
        }
    };
    let mut require = |valid: bool, message: &str| {
        if !valid {
            report
                .errors
                .push(format!("packaging/msi/Package.wxs: {message}"));
        }
    };
    for id in [
        "EXOSNAP_DISTRIBUTION_OWNER",
        "EXOSNAP_RESOLVED_DISTRIBUTION_OWNER",
    ] {
        require(
            find("Property", "Id", id).is_some_and(|node| {
                node.attribute("Secure") == Some("yes") && node.attribute("Value").is_none()
            }),
            "distribution ownership properties must be secure with no premature default",
        );
    }
    for private in [
        "ExoSnapDistributionOwnerRemembered",
        "ExoSnapDistributionOwnerPresent",
        "ExoSnapDistributionOwnerString",
        "ExoSnapInstallPath",
        "ExoSnapLegacyInstallPath",
        "ExoSnapSetupManaged",
        "ExoSnapHiddenCurrentMsi",
        "ExoSnapHiddenRelatedMsi",
        "ExoSnapOtherScopeInstalled",
    ] {
        require(
            !doc.descendants().any(|node| {
                node.attribute("Id") == Some(private)
                    && (node.has_tag_name("Property") || node.has_tag_name("RegistrySearch"))
            }),
            "remembered scope state must come only from the native probe, without an authored default or AppSearch input",
        );
    }
    let fixed_scopes = text
        .split_once("<?if $(var.ExoSnapPerUser) = 1 ?>")
        .and_then(|(_, branches)| branches.split_once("<?else ?>"))
        .and_then(|(user, machine)| {
            machine
                .split_once("<?endif ?>")
                .map(|(machine, _)| (user, machine))
        })
        .is_some_and(|(user, machine)| {
            user.contains("<?define ProductHive = HKCU ?>")
                && user.contains("<?define PackageScope = perUser ?>")
                && user.contains("{8D129210-E66F-46F7-A558-D77D9151F0A8}")
                && machine.contains("<?define ProductHive = HKLM ?>")
                && machine.contains("<?define PackageScope = perMachine ?>")
                && machine.contains("{8988DAFC-3AE4-4788-BA6D-62E3F73C7A7D}")
        });
    require(
        fixed_scopes
            && find("Package", "Scope", "$(var.PackageScope)").is_some()
            && find("CustomAction", "Id", "SelectInstallScope").is_none()
            && find("Property", "Id", "ExoSnapPackageIsPerUser").is_some_and(|node| node.attribute("Value") == Some("1") && node.attribute("Secure").is_none())
            && text.contains("<?if $(var.ExoSnapPerUser) = 1 ?>\n    <Property Id=\"ExoSnapPackageIsPerUser\" Value=\"1\" />\n    <?endif ?>"),
        "package scope and registry hive must be fixed by per-user authoring, never selected by public properties",
    );
    require(
        doc.descendants().any(|node| {
            node.has_tag_name("Launch")
                && node.attribute("Condition")
                    == Some("Installed OR NOT ExoSnapOtherScopeInstalled")
        }),
        "new installations must refuse an existing opposite-scope registration",
    );
    let caller_condition = "NOT EXOSNAP_DISTRIBUTION_OWNER OR EXOSNAP_DISTRIBUTION_OWNER = \"direct\" OR EXOSNAP_DISTRIBUTION_OWNER = \"winget\" OR EXOSNAP_DISTRIBUTION_OWNER = \"chocolatey\"";
    require(
        doc.descendants().any(|node| {
            node.has_tag_name("Launch") && node.attribute("Condition") == Some(caller_condition)
        }),
        "distribution owner caller must reject values outside direct, winget and chocolatey",
    );
    require(
        find("RegistryValue", "Name", "DistributionOwner").is_some_and(|owner| {
            owner.attribute("Root") == Some("$(var.ProductHive)")
                && owner.attribute("Key") == Some("Software\\ExoSnap")
                && owner.attribute("Type") == Some("string")
                && owner.attribute("Value") == Some("[EXOSNAP_RESOLVED_DISTRIBUTION_OWNER]")
                && owner.parent().is_some_and(|component| {
                    component.has_tag_name("Component")
                        && ["installed", "InstallPath"].iter().all(|name| {
                            component.children().any(|node| {
                                node.has_tag_name("RegistryValue")
                                    && node.attribute("Name") == Some(name)
                                    && node.attribute("Root") == Some("$(var.ProductHive)")
                                    && node.attribute("Key") == Some("Software\\ExoSnap")
                            })
                        })
                })
        }),
        "distribution owner must be persisted with installed and InstallPath in the same fixed-scope product component",
    );
    require(
        find("Binary", "Id", "DistributionOwnerProbe").is_some_and(|node| {
            node.attribute("SourceFile") == Some("$(var.DistributionOwnerProbePath)")
        }) && find("CustomAction", "Id", "ProbeDistributionOwner").is_some_and(|node| {
            node.attribute("BinaryRef") == Some("DistributionOwnerProbe")
                && node.attribute("DllEntry") == Some("ProbeDistributionOwner")
                && node.attribute("Execute") == Some("immediate")
                && node.attribute("Return") == Some("check")
        }),
        "distribution owner presence requires the embedded read-only native probe",
    );
    for sequence in ["InstallUISequence", "InstallExecuteSequence"] {
        require(
            doc.descendants()
                .filter(|node| node.has_tag_name(sequence))
                .flat_map(|node| node.children())
                .any(|node| {
                    node.has_tag_name("Custom")
                        && node.attribute("Action") == Some("ProbeDistributionOwner")
                        && node.attribute("After") == Some("AppSearch")
                        && node.attribute("Before").is_none()
                        && node.attribute("Condition").is_none()
                }),
            "distribution owner presence must be checked after AppSearch in both sequences before resolving ownership",
        );
    }
    let actions = [
        (
            "ResolveDistributionOwnerFromCaller",
            "[EXOSNAP_DISTRIBUTION_OWNER]",
            "ProbeDistributionOwner",
            "EXOSNAP_DISTRIBUTION_OWNER",
        ),
        (
            "ResolveDistributionOwnerFromRegistry",
            "[ExoSnapDistributionOwnerRemembered]",
            "ResolveDistributionOwnerFromCaller",
            "NOT EXOSNAP_DISTRIBUTION_OWNER AND ExoSnapDistributionOwnerRemembered AND ExoSnapDistributionOwnerString",
        ),
        (
            "ResolveDistributionOwnerUnknown",
            "unknown",
            "ResolveDistributionOwnerFromRegistry",
            "NOT EXOSNAP_DISTRIBUTION_OWNER AND ExoSnapDistributionOwnerPresent AND (NOT ExoSnapDistributionOwnerRemembered OR NOT ExoSnapDistributionOwnerString)",
        ),
        (
            "ResolveDistributionOwnerDefault",
            "direct",
            "ResolveDistributionOwnerUnknown",
            "NOT EXOSNAP_DISTRIBUTION_OWNER AND NOT ExoSnapDistributionOwnerRemembered AND NOT ExoSnapDistributionOwnerPresent",
        ),
    ];
    for (id, value, after, condition) in actions {
        require(
            find("CustomAction", "Id", id).is_some_and(|node| {
                node.attribute("Property") == Some("EXOSNAP_RESOLVED_DISTRIBUTION_OWNER")
                    && node.attribute("Value") == Some(value)
            }),
            "distribution owner must resolve caller, persisted marker, then direct with property actions",
        );
        for sequence in ["InstallUISequence", "InstallExecuteSequence"] {
            require(
                doc.descendants()
                    .filter(|node| node.has_tag_name(sequence))
                    .flat_map(|node| node.children())
                    .any(|node| {
                        node.has_tag_name("Custom")
                            && node.attribute("Action") == Some(id)
                            && node.attribute("After") == Some(after)
                            && node.attribute("Before").is_none()
                            && node.attribute("Condition") == Some(condition)
                    }),
                "distribution ownership must resolve after AppSearch in both UI and execute sequences before product removal",
            );
        }
    }
    require(
        doc.descendants().any(|node| {
            node.has_tag_name("MajorUpgrade")
                && node.attribute("Schedule") == Some("afterInstallInitialize")
        }),
        "major upgrades must remove the previous product inside the rollback transaction",
    );
}

#[cfg(test)]
mod tests {
    use super::*;

    const PACKAGE: &str = include_str!("../../../../packaging/msi/Package.wxs");

    #[test]
    fn existing_empty_owner_requires_a_native_presence_probe() {
        let doc = roxmltree::Document::parse(PACKAGE).unwrap();
        assert!(doc.descendants().any(|node| node.has_tag_name("Binary")
            && node.attribute("Id") == Some("DistributionOwnerProbe")
            && node.attribute("SourceFile") == Some("$(var.DistributionOwnerProbePath)")));
        assert!(
            doc.descendants()
                .any(|node| node.has_tag_name("CustomAction")
                    && node.attribute("Id") == Some("ProbeDistributionOwner")
                    && node.attribute("BinaryRef") == Some("DistributionOwnerProbe")
                    && node.attribute("DllEntry") == Some("ProbeDistributionOwner")
                    && node.attribute("Execute") == Some("immediate"))
        );
        assert!(
            doc.descendants()
                .any(|node| node.has_tag_name("CustomAction")
                    && node.attribute("Id") == Some("ResolveDistributionOwnerUnknown")
                    && node.attribute("Value") == Some("unknown"))
        );
    }
    #[test]
    fn canonical_msi_ownership_schema_is_present() {
        let mut report = ValidationReport::default();
        validate(PACKAGE, &mut report);
        let doc = roxmltree::Document::parse(PACKAGE).unwrap();
        assert!(
            doc.descendants()
                .any(|node| node.attribute("Id") == Some("EXOSNAP_DISTRIBUTION_OWNER")),
            "missing secure distribution caller property"
        );
        assert!(report.ok(), "{:?}", report.errors);
    }

    #[test]
    fn probe_outputs_cannot_be_supplied_by_authored_properties() {
        for property in [
            "ExoSnapDistributionOwnerRemembered",
            "ExoSnapDistributionOwnerPresent",
            "ExoSnapDistributionOwnerString",
            "ExoSnapInstallPath",
            "ExoSnapLegacyInstallPath",
            "ExoSnapSetupManaged",
            "ExoSnapHiddenCurrentMsi",
            "ExoSnapHiddenRelatedMsi",
            "ExoSnapOtherScopeInstalled",
        ] {
            for count in [1, 2] {
                let authored = format!(r#"<Property Id="{property}" Value="1" />"#).repeat(count);
                let mutated = PACKAGE.replace("</Package>", &format!("{authored}</Package>"));
                let mut report = ValidationReport::default();
                validate(&mutated, &mut report);
                assert!(
                    !report.ok(),
                    "{count} authored {property} properties escaped validation"
                );
            }
        }
    }

    #[test]
    fn ownership_schema_rejects_missing_defaults_and_non_authoritative_markers() {
        for (from, to) in [
            (
                "Id=\"EXOSNAP_DISTRIBUTION_OWNER\" Secure=\"yes\"",
                "Id=\"EXOSNAP_DISTRIBUTION_OWNER\" Value=\"direct\" Secure=\"yes\"",
            ),
            (
                "Id=\"EXOSNAP_DISTRIBUTION_OWNER\" Secure=\"yes\"",
                "Id=\"EXOSNAP_DISTRIBUTION_OWNER\"",
            ),
            (
                "DllEntry=\"ProbeDistributionOwner\"",
                "DllEntry=\"OtherProbe\"",
            ),
            (
                "After=\"AppSearch\" />",
                "After=\"RemoveExistingProducts\" />",
            ),
            ("Value=\"unknown\"", "Value=\"direct\""),
            ("AND ExoSnapDistributionOwnerString", ""),
            (
                "AND NOT ExoSnapDistributionOwnerPresent",
                "AND ExoSnapDistributionOwnerPresent",
            ),
            ("ProductHive = HKCU", "ProductHive = HKLM"),
            ("Name=\"DistributionOwner\"", "Name=\"OtherOwner\""),
            (
                "Value=\"[EXOSNAP_RESOLVED_DISTRIBUTION_OWNER]\"",
                "Value=\"direct\"",
            ),
            (
                "EXOSNAP_DISTRIBUTION_OWNER = \"direct\"",
                "EXOSNAP_DISTRIBUTION_OWNER ~= \"direct\"",
            ),
            (
                "After=\"ProbeDistributionOwner\" Condition=\"EXOSNAP_DISTRIBUTION_OWNER\"",
                "After=\"RemoveExistingProducts\" Condition=\"EXOSNAP_DISTRIBUTION_OWNER\"",
            ),
            (
                "Value=\"[ExoSnapDistributionOwnerRemembered]\"",
                "Value=\"direct\"",
            ),
            (
                "NOT EXOSNAP_DISTRIBUTION_OWNER AND NOT ExoSnapDistributionOwnerRemembered",
                "NOT EXOSNAP_DISTRIBUTION_OWNER",
            ),
        ] {
            assert!(
                PACKAGE.contains(from),
                "fixture does not carry mutation target {from}"
            );
            let mut report = ValidationReport::default();
            validate(&PACKAGE.replace(from, to), &mut report);
            assert!(!report.ok(), "mutation escaped: {from} -> {to}");
        }
        let marker_start = PACKAGE.find("        <RegistryValue Root=\"$(var.ProductHive)\"\n                       Key=\"Software\\ExoSnap\"\n                       Name=\"DistributionOwner\"").unwrap();
        let marker_end = marker_start + PACKAGE[marker_start..].find("/>").unwrap() + 2;
        let marker = &PACKAGE[marker_start..marker_end];
        let moved = PACKAGE.replace(marker, "").replace("    <Component Id=\"LegacyHandoff\"", &format!("    <Component Id=\"WrongOwner\" Directory=\"INSTALLFOLDER\">{marker}</Component>\n    <Component Id=\"LegacyHandoff\""));
        let mut report = ValidationReport::default();
        validate(&moved, &mut report);
        assert!(
            !report.ok(),
            "ownership moved outside authoritative product component"
        );
    }
}
