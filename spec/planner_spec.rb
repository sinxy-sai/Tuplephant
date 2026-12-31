require_relative 'sql_helper'

describe 'statistics and physical operators' do
  include SqlHelper

  it 'rechecks hash collisions and preserves null-extended rows' do
    execute('CREATE TABLE a(k INT); CREATE TABLE b(k INT);
      INSERT INTO a VALUES (1),(2),(3),(4),(NULL);
      INSERT INTO b VALUES (1),(1),(3),(1025),(NULL);')
    sql = 'SELECT a.k,b.k FROM a LEFT JOIN b ON b.k=a.k ORDER BY 1,2;'
    before = execute(sql)
    execute('ANALYZE a; ANALYZE b;')
    expect(execute("EXPLAIN ANALYZE #{sql}")).to include('Left Hash Join on b.k (stats rows=5, scanned=5)')
    expect(execute(sql)).to eq(before)
    expect(before).to include('SELECT 6')
    execute('CREATE INDEX bk ON b(k); ANALYZE b;')
    expect(execute('EXPLAIN SELECT * FROM b WHERE k=1;')).to include('Seq Scan on b')
  end

  it 'merges sorted runs with text, hidden keys, offset and limit' do
    rows = (1..4500).to_a.shuffle(random: Random.new(13)).map { |i| "(#{i},'s#{i%11}')" }
    execute("CREATE TABLE t(id INT, s TEXT); INSERT INTO t VALUES #{rows.join(',')};")
    sql = 'SELECT id,s FROM t WHERE id>10 ORDER BY s,id+1 DESC LIMIT 300 OFFSET 1999;'
    expect(execute("EXPLAIN ANALYZE #{sql}")).to include('External Merge Sort')
    expected = (11..4500).sort_by { |i| ["s#{i%11}",-i] }[1999,300]
    expect(execute(sql)[1...-1]).to eq(expected.map { |i| "#{i} | s#{i%11}" })
  end

  it 'treats both representations of floating point zero as the same key' do
    execute('CREATE TABLE a(k REAL); CREATE TABLE b(k REAL);
      INSERT INTO a VALUES (-0.0),(0.0),(1.5),(2.5);
      INSERT INTO b VALUES (0.0),(1.5),(3.0),(NULL); ANALYZE a; ANALYZE b;')
    expect(execute('SELECT COUNT(*) FROM a JOIN b ON a.k=b.k;')).to include('3')
    expect(execute('SELECT DISTINCT k FROM a;')).to include('SELECT 3')
  end
end
