CREATE TABLE IF NOT EXISTS teams (id INT, name TEXT(20));
CREATE TABLE IF NOT EXISTS teams (other INT);
CREATE TABLE scores (team_id INT, points INT);
INSERT INTO teams (name, id) VALUES ('Alpha', 1), ('Beta', 2), ('Gamma', 3);
INSERT INTO scores VALUES (1, 10), (1, 20), (2, -3), (2, 11);
INSERT INTO scores VALUES (1, 99), (2, 'invalid');
SELECT t.name AS team, COUNT(*) AS n, SUM(s.points) AS points
FROM teams AS t LEFT JOIN scores AS s ON t.id = s.team_id
GROUP BY team HAVING n > 1 OR SUM(s.points) > 20
ORDER BY points DESC LIMIT 1 OFFSET 1;
SELECT t.name, COUNT(s.points), COUNT(*), SUM(s.points), AVG(s.points), MIN(s.points), MAX(s.points), TOTAL(s.points)
FROM teams t LEFT OUTER JOIN scores s ON t.id = s.team_id GROUP BY 1 ORDER BY 1;
SELECT t.name, s.points FROM teams t LEFT JOIN scores s ON t.id = s.team_id
WHERE NOT (s.points = 10) ORDER BY 1, 2;
SELECT t.name FROM teams t LEFT JOIN scores s ON t.id = s.team_id WHERE s.points IS NULL;
SELECT a.name, b.name FROM teams a JOIN teams b ON a.id = b.id WHERE a.id = 2;
SELECT t.name FROM teams t LEFT JOIN scores s ON t.id = s.team_id GROUP BY t.id, t.name ORDER BY SUM(s.points) DESC, t.id;
SELECT DISTINCT COUNT(*) AS n FROM scores GROUP BY team_id ORDER BY n;
SELECT SUM(points), AVG(points), MIN(points), MAX(points), TOTAL(points), COUNT(points) FROM scores WHERE team_id = 99;
SELECT COUNT(*) AS n FROM scores HAVING SUM(points) > 100;
SELECT name FROM teams GROUP BY name HAVING NOT (name = 'Beta') ORDER BY 1;
SELECT name FROM teams WHERE name LIKE 'a%a' OR name LIKE 'B_t_' ORDER BY 1;
SELECT name FROM teams WHERE id BETWEEN 1 AND 3 AND id NOT IN (1, 3) AND name NOT LIKE '%Z%';
SELECT t.name FROM teams t LEFT JOIN scores s ON t.id = s.team_id
WHERE s.points NOT BETWEEN -5 AND 20 OR s.points IS NULL;
SELECT MIN(name), MAX(name) FROM teams;
SELECT name, MAX(id) FROM teams;
INSERT INTO scores VALUES (9, 9223372036854775807), (9, 1);
SELECT SUM(points) FROM scores WHERE team_id = 9;
ALTER TABLE scores RENAME COLUMN points TO value;
ALTER TABLE scores RENAME TO results;
BEGIN;
ALTER TABLE results RENAME TO temporary;
ROLLBACK;
SELECT MAX(value) AS highest FROM results WHERE team_id = 1;
