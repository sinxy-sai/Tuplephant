require_relative 'sql_helper'

describe 'incremental indexes' do
  include SqlHelper

  it 'splits, merges, swaps keys, and checks all columns before publishing' do
    rows = (0...1300).to_a.shuffle(random: Random.new(7)).map { |n| "(#{n},#{n/10},#{n%10})" }
    execute("CREATE TABLE t(id INT PRIMARY KEY, a INT, b INT); INSERT INTO t VALUES #{rows.join(',')};
             CREATE UNIQUE INDEX pairs ON t(a,b);")
    execute('INSERT INTO t VALUES (2000,2,2);', error: 'duplicate key')
    execute('UPDATE t SET b=9-b WHERE a=2; DELETE FROM t WHERE id>=30;')
    expect(execute('SELECT id FROM t WHERE a=2 AND b=2;')).to include('27')
    execute('UPDATE t SET b=8 WHERE id=27;', error: 'duplicate key')
    execute('DELETE FROM t WHERE a>=0; INSERT INTO t VALUES (2,NULL,0),(1,NULL,0);')
    expect(execute('SELECT COUNT(*) FROM t WHERE id>0;')).to include('2')
    execute('DROP INDEX pairs; INSERT INTO t VALUES (3,1,2),(4,1,2);')
    execute('CREATE UNIQUE INDEX pairs ON t(a,b);', error: 'duplicate key')
    expect(execute('SELECT id FROM t WHERE a=1 ORDER BY id;')).to include('3','4')
  end

  it 'writes one heap page for fixed-width non-key updates' do
    execute('CREATE TABLE t(id INT PRIMARY KEY, v INT); INSERT INTO t VALUES (1,2);')
    size = File.size(@file)
    execute('UPDATE t SET v=v+1 WHERE id=1;')
    expect(File.size(@file)-size).to eq(4116)
    expect(execute('SELECT v FROM t WHERE id=1;')).to include('3')
  end
end
