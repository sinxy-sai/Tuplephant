require_relative 'sql_helper'
require 'socket'

describe 'PostgreSQL simple query protocol' do
  include SqlHelper

  def server
    dir = File.dirname(@file)
    @socket = File.join(dir, '.s.PGSQL.5432')
    error, log = IO.pipe
    pid = Process.spawn('./tuplephant', '--serve', @file, dir, err: log)
    log.close
    Timeout.timeout(8) do
      expect(error.gets).to include('Tuplephant listening')
      yield
    end
  ensure
    error.close
    Process.kill('TERM', pid) rescue nil
    Process.wait(pid)
  end

  def response(socket)
    frames = []
    loop do
      type = socket.read(1)
      length = socket.read(4).unpack1('N')
      payload = socket.read(length - 4)
      frames << [type, payload]
      return frames if type == 'Z'
    end
  end

  def connect
    client = UNIXSocket.new(@socket)
    client.write([8, 80877103].pack('NN'))
    expect(client.read(1)).to eq('N')
    data = [196608].pack('N') + "user\0local\0database\0tuplephant\0\0"
    client.write([data.bytesize + 4].pack('N') + data)
    frames = response(client)
    expect(frames.first).to eq(['R', [0].pack('N')])
    params = frames.filter_map { |tag, data| data.split("\0") if tag == 'S' }.to_h
    expect(params.fetch('server_version')).to include('Tuplephant')
    expect(frames.last).to eq(['Z', 'I'])
    client
  end

  def query(client, sql)
    client.write('Q' + [sql.bytesize + 5].pack('N') + sql + "\0")
    response(client)
  end

  it 'rejects a shared socket directory' do
    dir = File.join(File.dirname(@file), 'shared')
    Dir.mkdir(dir)
    File.chmod(0755, dir)
    _, err, status = Open3.capture3('./tuplephant', '--serve', @file, dir)
    expect(status).not_to be_success
    expect(err).to include('private socket directory')
  end

  it 'speaks v3 framing, encodes NULL and rolls back a failed query batch' do
    server do
      c = connect
      expect(query(c, '   ;')).to eq([['I', ''], ['Z', 'I']])
      query(c, 'CREATE TABLE t (id INT PRIMARY KEY, s TEXT);')
      result = query(c, "INSERT INTO t VALUES (1, 'a;'); INSERT INTO t VALUES (1, 'b');")
      expect(result.assoc('E').last).to include('duplicate key')
      expect(result.last).to eq(['Z', 'I'])
      rows = query(c, 'SELECT COUNT(*), NULL, true FROM t;')
      expect(rows.map(&:first)).to eq(%w[T D C Z])
      expect(rows.assoc('D').last).to eq([3, 1].pack('nN') + '0' + [-1,1].pack('NN') + 't')
      expect(rows.assoc('C').last).to eq("SELECT 1\0")
      expect(query(c, 'BEGIN; SELECT 1/0;').last).to eq(['Z', 'E'])
      expect(query(c, 'ROLLBACK;').last).to eq(['Z', 'I'])
      c.close
    end
  end

  it 'isolates two simultaneous clients and drops unfinished writes on disconnect' do
    execute('CREATE TABLE t (n INT); INSERT INTO t VALUES (1);')
    server do
      a, b = connect, connect
      expect(query(a, 'BEGIN;').last).to eq(['Z', 'T'])
      query(b, 'UPDATE t SET n=2;')
      expect(query(a, 'SELECT n FROM t;').assoc('D').last).to end_with('1')
      query(a, 'DELETE FROM t;')
      expect(query(a, 'COMMIT;').assoc('E').last).to include('40001')
      query(a, 'ROLLBACK; BEGIN; DELETE FROM t;')
      a.close
      expect(query(b, 'SELECT n FROM t;').assoc('D').last).to end_with('2')
      b.close
    end
    expect(execute('SELECT n FROM t;')).to include('2')
  end

  it 'accepts text parameters and recovers at Sync after a bad Bind' do
    server do
      c = connect
      packet = ->(tag, data) { tag + [data.bytesize+4].pack('N') + data }
      parse = packet.call('P', "\0SELECT $1, '$1'\0" + [1,25].pack('nN'))
      bind = packet.call('B', "\0\0" + [0,1,3].pack('nnN') + "a'b" + [0].pack('n'))
      describe = packet.call('D', "P\0")
      run = packet.call('E', "\0" + [0].pack('N'))
      sync = packet.call('S', '')
      c.write(parse + bind + describe + run + sync)
      frames = response(c)
      expect(frames.map(&:first)).to eq(%w[1 2 T D C Z])
      expect(frames.assoc('D').last).to include("a'b",'$1')
      c.write(packet.call('B', "\0") + run + sync)
      expect(response(c).map(&:first)).to eq(%w[E Z])
      expect(query(c, 'SELECT 1;').last).to eq(['Z','I'])
      c.close
    end
  end
end
