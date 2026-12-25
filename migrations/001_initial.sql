CREATE TABLE IF NOT EXISTS schema_version (
    version SMALLINT UNSIGNED PRIMARY KEY,
    applied_at TIMESTAMP(6) NOT NULL DEFAULT CURRENT_TIMESTAMP(6)
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS tribes (
    id BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY,
    revision BIGINT UNSIGNED NOT NULL DEFAULT 1,
    roster JSON NOT NULL
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS tribe_members (
    account_id CHAR(32) CHARACTER SET ascii COLLATE ascii_bin PRIMARY KEY,
    tribe_id BIGINT UNSIGNED NOT NULL,
    FOREIGN KEY (tribe_id) REFERENCES tribes(id)
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS map_links (
    map_id VARCHAR(48) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
    tribe_id BIGINT UNSIGNED NOT NULL,
    local_id INT UNSIGNED,
    reservation CHAR(36) CHARACTER SET ascii COLLATE ascii_bin,
    PRIMARY KEY (map_id, tribe_id),
    UNIQUE (map_id, local_id),
    FOREIGN KEY (tribe_id) REFERENCES tribes(id)
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS tribe_events (
    tribe_id BIGINT UNSIGNED NOT NULL,
    revision BIGINT UNSIGNED NOT NULL,
    actor VARCHAR(64) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
    map_id VARCHAR(48) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
    action VARCHAR(24) NOT NULL,
    event_id CHAR(36) CHARACTER SET ascii COLLATE ascii_bin NOT NULL UNIQUE,
    created_at TIMESTAMP(6) NOT NULL DEFAULT CURRENT_TIMESTAMP(6),
    PRIMARY KEY (tribe_id, revision),
    FOREIGN KEY (tribe_id) REFERENCES tribes(id)
) ENGINE=InnoDB;

INSERT IGNORE INTO schema_version(version) VALUES (1);
