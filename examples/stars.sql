-- Run against an empty file with ./tuplephant --sql stars.db < examples/stars.sql
BEGIN;
CREATE TABLE users (id INT PRIMARY KEY, name TEXT NOT NULL);
CREATE TABLE repos (id INT PRIMARY KEY, name TEXT UNIQUE);
CREATE TABLE stars (
    user_id INT REFERENCES users(id),
    repo_id INT REFERENCES repos(id),
    PRIMARY KEY (user_id, repo_id)
);
INSERT INTO users VALUES (1, 'Alice'), (2, 'Bob'), (3, 'Cam');
INSERT INTO repos VALUES (10, 'Tuplephant'), (20, 'mini-shell');
INSERT INTO stars VALUES (1, 10), (1, 20), (2, 10);
CREATE INDEX stars_by_user ON stars(user_id);
COMMIT;

-- Keep users who have not starred any repositories.
SELECT u.name, COUNT(s.repo_id) AS favorites
FROM users u LEFT JOIN stars s ON s.user_id = u.id
GROUP BY u.name ORDER BY favorites DESC, u.name;

EXPLAIN SELECT u.name, r.name
FROM users u JOIN stars s ON s.user_id = u.id
JOIN repos r ON r.id = s.repo_id
WHERE u.id = 1;

SELECT u.name, r.name
FROM users u JOIN stars s ON s.user_id = u.id
JOIN repos r ON r.id = s.repo_id
WHERE u.id = 1 ORDER BY r.name;
