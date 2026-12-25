CREATE TABLE IF NOT EXISTS roster_versions (
    tribe_id BIGINT UNSIGNED NOT NULL,
    revision BIGINT UNSIGNED NOT NULL,
    roster JSON NOT NULL,
    PRIMARY KEY (tribe_id, revision),
    FOREIGN KEY (tribe_id) REFERENCES tribes(id) ON DELETE CASCADE
) ENGINE=InnoDB;

INSERT IGNORE INTO roster_versions SELECT id, revision, roster FROM tribes;

CREATE TABLE IF NOT EXISTS roster_receipts (
    event_id CHAR(36) CHARACTER SET ascii COLLATE ascii_bin PRIMARY KEY,
    tribe_id BIGINT UNSIGNED NOT NULL,
    map_id VARCHAR(48) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
    revision BIGINT UNSIGNED NOT NULL,
    FOREIGN KEY (tribe_id) REFERENCES tribes(id) ON DELETE CASCADE
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS map_ownership (
    map_id VARCHAR(48) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
    tribe_id BIGINT UNSIGNED NOT NULL,
    settings JSON NOT NULL,
    PRIMARY KEY (map_id, tribe_id),
    FOREIGN KEY (map_id, tribe_id) REFERENCES map_links(map_id, tribe_id) ON DELETE CASCADE
) ENGINE=InnoDB;

INSERT IGNORE INTO schema_version(version) VALUES (2);
