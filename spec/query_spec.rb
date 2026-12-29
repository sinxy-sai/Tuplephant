require_relative 'sql_helper'

describe 'query plans' do
  include SqlHelper

  let(:stars) do
    <<~SQL
      CREATE TABLE users (id INT PRIMARY KEY, name TEXT);
      CREATE TABLE repos (id INT PRIMARY KEY, name TEXT);
      CREATE TABLE stars (u INT REFERENCES users(id), r INT REFERENCES repos(id), PRIMARY KEY (u,r));
      INSERT INTO users VALUES (1,'Alice'), (2,'Bob'), (3,'Cam');
      INSERT INTO repos VALUES (10,'mini-database'), (20,'mini-shell');
      INSERT INTO stars VALUES (1,10), (2,10), (1,20);
    SQL
  end

  it 'binds three sources and keeps unmatched rows in a left join' do
    execute(stars)
    sql = <<~SQL
      SELECT u.name, COUNT(s.r) AS favorites, MIN(r.name) AS first_repo
      FROM users AS u LEFT JOIN stars s ON s.u = u.id
      LEFT OUTER JOIN repos r ON r.id = s.r
      GROUP BY u.name ORDER BY favorites DESC, u.name;
    SQL
    expect(execute(sql)).to eq(['name | favorites | first_repo',
      'Alice | 2 | mini-database', 'Bob | 1 | mini-database', 'Cam | 0 | NULL', 'SELECT 3'])
    expect(execute('EXPLAIN ' + sql)).to include('Left Nested Loop -> Seq Scan on s')
    execute('CREATE INDEX star_user ON stars(u);')
    expect(execute('EXPLAIN ' + sql)).to include('Left Nested Loop -> Index Scan on s.u using star_user')
    expect(execute(sql)).to include('Cam | 0 | NULL', 'Alice | 2 | mini-database')
    expect(execute('SELECT u.name FROM stars s JOIN users u ON u.id=s.u WHERE s.r=20;'))
      .to eq(%w[name Alice] + ['SELECT 1'])
    execute('SELECT id FROM users u JOIN repos r ON u.id=r.id;', error: 'ambiguous')
    execute('SELECT name, COUNT(*) FROM users;', error: 'ungrouped')
  end

  it 'treats nulls consistently in grouped, empty and overflow aggregates' do
    execute("CREATE TABLE t (a INT, v INT); INSERT INTO t VALUES (NULL,2), (NULL,4), (1,NULL);")
    expect(execute('SELECT a, COUNT(*), COUNT(v), SUM(v), MIN(v), MAX(v) FROM t GROUP BY a ORDER BY 1;'))
      .to include('1 | 1 | 0 | NULL | NULL | NULL', 'NULL | 2 | 2 | 6 | 2 | 4')
    expect(execute('SELECT DISTINCT a FROM t ORDER BY a LIMIT 2;')).to eq(['a','1','NULL','SELECT 2'])
    expect(execute('SELECT COUNT(*), SUM(v) FROM t WHERE false;')).to include('0 | NULL')
    expect(execute('SELECT a FROM t WHERE false GROUP BY a;')).to include('SELECT 0')
    execute('INSERT INTO t VALUES (2,9223372036854775807);')
    execute('SELECT SUM(v) FROM t;', error: 'SUM overflow')
  end

  it 'matches a sequential scan across multiple index leaves and after writes' do
    execute('CREATE TABLE t (id INT PRIMARY KEY, v INT, tag TEXT);')
    values = (1..1200).to_a.shuffle(random: Random.new(123)).map do |i|
      "(#{i},#{i % 10 == 0 ? 'NULL' : i % 37},'k#{i % 3}')"
    end
    execute("INSERT INTO t VALUES #{values.join(',')};")
    probes = ['v=5','v>=36','v>36','v<=1','v<0','5<v AND v<=10','v=NULL',
              "tag='k2'", "tag<'k2'",'v IS NULL','v=2 OR v=4']
    queries = probes.map { |p| "SELECT id FROM t WHERE #{p} ORDER BY id;" }.join
    expected = execute(queries)
    execute('CREATE INDEX by_v ON t(v); CREATE INDEX by_tag ON t(tag);')
    expect(execute(queries)).to eq(expected)
    expect(execute('EXPLAIN SELECT id FROM t WHERE id = 17;')).to include('Index Scan on t.id using unique key')
    execute("BEGIN; UPDATE t SET v=-5 WHERE id<=50; DELETE FROM t WHERE id=1; COMMIT;")
    expect(execute('SELECT id FROM t WHERE v=-5 ORDER BY id LIMIT 3 OFFSET 1;'))
      .to eq(['id','3','4','5','SELECT 3'])
    execute("BEGIN; DROP INDEX by_v; DELETE FROM t; ROLLBACK;")
    expect(execute('SELECT COUNT(*) FROM t WHERE v=-5;')).to include('49')
    execute('DROP INDEX by_v;')
    expect(execute('EXPLAIN SELECT id FROM t WHERE v=1;')).to include('Seq Scan on t')
    execute('DROP TABLE t; CREATE TABLE t(id INT PRIMARY KEY); INSERT INTO t VALUES (1);')
    expect(execute('SELECT * FROM t WHERE id=1;')).to eq(['id','1','SELECT 1'])
  end
end
