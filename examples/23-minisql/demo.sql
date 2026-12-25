-- a small schema
CREATE TABLE people (id INT, name TEXT, city TEXT, age INT);
INSERT INTO people VALUES
  (1, 'Ada', 'London', 36), (2, 'Grace', 'New York', 45), (3, 'Linus', 'Helsinki', 28),
  (4, 'Margaret', 'Boston', 33), (5, 'Ken', 'New York', 52), (6, 'Barbara', 'Boston', NULL),
  (7, 'O''Brien', 'Dublin', 41);
SELECT * FROM people WHERE age >= 40 ORDER BY age DESC;
SELECT name, city FROM people WHERE city = 'Boston' OR (city = 'New York' AND age < 50);
SELECT city, COUNT(*), AVG(age), MAX(age) FROM people GROUP BY city ORDER BY city;
SELECT COUNT(*), MIN(name), MAX(name) FROM people;
UPDATE people SET age = 30 WHERE name = 'Barbara';
DELETE FROM people WHERE age < 30;
SELECT name, age FROM people ORDER BY age LIMIT 3;
-- errors are reported per statement and the script goes on
SELECT nope FROM people;
INSERT INTO people VALUES (8, 'Short');
INSERT INTO people VALUES ('x', 'y', 'z', 1);
SELECT * FROM missing;
SELECT name FROM people WHERE age > 30 extra;
