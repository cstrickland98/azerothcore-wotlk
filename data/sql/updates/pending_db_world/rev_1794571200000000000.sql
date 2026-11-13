--
DELETE FROM `command` WHERE `name` = 'debug threading violations';
INSERT INTO `command` (`name`, `security`, `help`) VALUES
('debug threading violations', 1, '.debug threading violations\nLists the map-threading rules broken since startup (MapUpdate.ThreadsPerMap > 1), one line per rule ID and site with its hit count, busiest first. Stacks of the first hits are in the maps.threading log.');
